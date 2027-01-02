#ifndef DRM_ATOMIC_OVERLAY_H
#define DRM_ATOMIC_OVERLAY_H

/*
经过多设备分析，已陷入适配地狱
特别是honor的局部刷新，联发科hwc 空闲plane 映射异常，直接打掉kernel drm方案
该文件已可以适配绝大多高通和联发科设备。
*/
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/pid.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/dma-fence.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/mman.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/workqueue.h>
#include <drm/drm_crtc.h>
#include <drm/drm_file.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_mode.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_plane.h>
#include <drm/drm_property.h>
#include "../inline_hook_frame.h"

#define OVERLAY_OBJECTS    32
#define OVERLAY_PROPERTIES 1024

// LS 先暂存帧，其他 mm 的 atomic 请求携带提交，真实完成后再通知 LS。
// 属性按对象分组连续存放，counts 指定各对象在扁平数组中的长度。
struct overlay_request
{
    struct drm_mode_atomic arg;
    uint32_t property_count;
    uint32_t objects[OVERLAY_OBJECTS];
    uint32_t counts[OVERLAY_OBJECTS];
    uint32_t properties[OVERLAY_PROPERTIES];
    uint64_t values[OVERLAY_PROPERTIES];
    int fence;
};

static int overlay_request_set(struct overlay_request *request, uint32_t object, uint32_t property, uint64_t value, bool replace)
{
    uint32_t offset = 0;
    uint32_t index = 0;
    for (; index < request->arg.count_objs; ++index)
    {
        if (request->objects[index] == object) break;
        offset += request->counts[index];
    }
    if (index < request->arg.count_objs)
    {
        for (uint32_t entry = offset; entry < offset + request->counts[index]; ++entry)
            if (request->properties[entry] == property)
            {
                if (replace) request->values[entry] = value;
                return 0;
            }
        offset += request->counts[index];
    }
    if (request->property_count == OVERLAY_PROPERTIES || index == OVERLAY_OBJECTS) return -E2BIG;
    if (index == request->arg.count_objs)
    {
        request->objects[index] = object;
        request->counts[index] = 0;
        ++request->arg.count_objs;
    }
    // 插入属性时整体后移后续分组，保持对象与属性的对应关系。
    __builtin_memmove(request->properties + offset + 1, request->properties + offset, (request->property_count - offset) * sizeof(request->properties[0]));
    __builtin_memmove(request->values + offset + 1, request->values + offset, (request->property_count - offset) * sizeof(request->values[0]));
    request->properties[offset] = property;
    request->values[offset] = value;
    ++request->counts[index];
    ++request->property_count;
    return 0;
}

struct overlay_frame
{
    struct overlay_request request;
    struct drm_device *device;
    struct drm_framebuffer *framebuffer;
    struct file *file;
    // acquire 等 GPU；done 返回给 LS；submitted 跟踪原生显示提交的完成。
    struct dma_fence *acquire;
    struct dma_fence *done;
    struct dma_fence *submitted;
    struct dma_fence_cb finished;
    // 已被原生提交接受，不代表已经显示完成。
    bool committed;
    uint32_t connector;
    uint32_t connector_property;
    uint32_t plane;
    uint32_t crtc;
    uint32_t fence_property;
};

enum overlay_ref_type
{
    OVERLAY_REF_MASTER,
    OVERLAY_REF_ATOMIC,
    OVERLAY_REF_COUNT,
};

// 承载提交按 merge -> submit 加锁；LS 入队和完成回收只取 submit。
// control 单独串行化启动与停止。
static DEFINE_MUTEX(overlay_submit_lock);
static DEFINE_MUTEX(overlay_merge_lock);
static DEFINE_MUTEX(overlay_control_lock);
static struct
{
    struct mm_struct *mm;
    struct pid *pid;
    int refs[OVERLAY_REF_COUNT];
    // API 指针与帧资源一起受入口引用保护，停用并排空后才清零。
    struct dma_fence *(*create_fence)(struct drm_crtc *crtc);
    int (*get_plane)(struct drm_device *dev, void *data, struct drm_file *file);
    int (*get_property)(struct drm_mode_object *object, struct drm_property *property, uint64_t *value);
    struct drm_mode_object *(*find_object)(struct drm_device *dev, struct drm_file *file, uint32_t id, uint32_t type);
    struct drm_framebuffer *(*find_framebuffer)(struct drm_device *dev, struct drm_file *file, uint32_t id);
    int (*atomic_ioctl)(struct drm_device *dev, void *data, struct drm_file *file);
    // 两格包含待融合和已提交未完成帧；active 保活最近完成的显示帧。
    uint32_t pending_count;
    struct overlay_frame *pending[2];
    struct overlay_frame *active;
    // 保存 HWC 原始时钟投票，撤层时恢复，避免把叠加预算当成基线。
    uint32_t clock_crtc;
    uint32_t clock_property;
    uint64_t clock_rate;
} overlay_current;

static void overlay_frame_put(struct overlay_frame *frame, int status)
{
    if (!frame) return;
    if (frame->submitted) dma_fence_remove_callback(frame->submitted, &frame->finished);
    // 失败或取消也必须结束 LS 的等待，不能留下永不完成的 fence。
    if (frame->done && !dma_fence_is_signaled(frame->done))
    {
        if (status) dma_fence_set_error(frame->done, status);
        dma_fence_signal(frame->done);
    }
    dma_fence_put(frame->submitted);
    dma_fence_put(frame->done);
    dma_fence_put(frame->acquire);
    if (frame->framebuffer) drm_framebuffer_put(frame->framebuffer);
    if (frame->file) fput(frame->file);
    kfree(frame);
}

static void overlay_pop_pending(uint32_t index)
{
    --overlay_current.pending_count;
    if (index < overlay_current.pending_count) overlay_current.pending[index] = overlay_current.pending[index + 1];
    overlay_current.pending[overlay_current.pending_count] = NULL;
}

// 持 submit 锁按队首顺序回收；新帧成功完成后才释放旧 active。
static void overlay_reap(void)
{
    while (overlay_current.pending_count)
    {
        struct overlay_frame *frame = overlay_current.pending[0];
        if (!frame->committed || !frame->submitted) return;
        int status = dma_fence_get_status(frame->submitted);
        if (!status) return;
        overlay_pop_pending(0);
        if (status < 0)
        {
            overlay_frame_put(frame, status);
            continue;
        }
        dma_fence_signal(frame->done);
        overlay_frame_put(overlay_current.active, 0);
        overlay_current.active = frame->framebuffer ? frame : NULL;
        if (!frame->framebuffer) overlay_frame_put(frame, 0);
    }
}

static void overlay_finish_work(struct work_struct *work)
{
    mutex_lock(&overlay_submit_lock);
    overlay_reap();
    mutex_unlock(&overlay_submit_lock);
}

static DECLARE_WORK(overlay_finish, overlay_finish_work);

static void overlay_finished(struct dma_fence *fence, struct dma_fence_cb *callback)
{
    // 回调可能在 fence 自旋锁内执行，只投递工作，不在这里取 mutex。
    schedule_work(&overlay_finish);
}

static int overlay_request_read(struct overlay_request *request, const struct drm_mode_atomic *arg)
{
    if (!arg->count_objs || arg->count_objs > OVERLAY_OBJECTS) return -E2BIG;
    request->arg = *arg;
    if (copy_from_user(request->objects, (void __user *)arg->objs_ptr, arg->count_objs * sizeof(uint32_t)) || copy_from_user(request->counts, (void __user *)arg->count_props_ptr, arg->count_objs * sizeof(uint32_t))) return -EFAULT;
    for (uint32_t index = 0; index < arg->count_objs; ++index)
    {
        if (request->counts[index] > OVERLAY_PROPERTIES - request->property_count) return -E2BIG;
        request->property_count += request->counts[index];
    }
    if (copy_from_user(request->properties, (void __user *)arg->props_ptr, request->property_count * sizeof(uint32_t)) || copy_from_user(request->values, (void __user *)arg->prop_values_ptr, request->property_count * sizeof(uint64_t))) return -EFAULT;
    return 0;
}

static int overlay_request_copy(struct overlay_request *destination, const struct overlay_request *source)
{
    uint32_t offset = 0;
    for (uint32_t object = 0; object < source->arg.count_objs; ++object)
        for (uint32_t property = 0; property < source->counts[object]; ++property, ++offset)
        {
            int status = overlay_request_set(destination, source->objects[object], source->properties[offset], source->values[offset], true);
            if (status) return status;
        }
    return 0;
}

__attribute__((no_sanitize("cfi", "kcfi"))) static int overlay_native(struct drm_device *device, struct drm_mode_atomic *arg, struct drm_file *client)
{
    return overlay_current.atomic_ioctl(device, arg, client);
}

static int overlay_commit(struct drm_device *device, struct drm_mode_atomic *arg, struct drm_file *client)
{
    // 调用前后持 submit 锁；原生等待期间让 LS 入队和旧帧回收继续推进。
    mutex_unlock(&overlay_submit_lock);
    int status = overlay_native(device, arg, client);
    mutex_lock(&overlay_submit_lock);
    return status;
}

// 保存请求与资源引用，返回代理完成 fence；此处不执行真实显示提交。
static int overlay_stage(struct drm_device *device, struct drm_mode_atomic *arg, struct drm_file *client, struct dma_fence **wait)
{
    if (arg->reserved || (arg->flags & ~(DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_ATOMIC_ALLOW_MODESET))) return -EOPNOTSUPP;
    if (overlay_current.pending_count >= ARRAY_SIZE(overlay_current.pending)) return -EBUSY;
    struct overlay_frame *frame = kzalloc(sizeof(*frame), GFP_KERNEL);
    if (!frame) return -ENOMEM;
    frame->device = device;
    int status = overlay_request_read(&frame->request, arg);
    if (status) goto fail;
    uint32_t offset = 0;
    uint32_t framebuffer = 0;
    uint64_t output = 0;
    struct drm_crtc *crtc = NULL;
    for (uint32_t object = 0; object < arg->count_objs; ++object)
    {
        struct drm_mode_object *found = overlay_current.find_object(device, client, frame->request.objects[object], DRM_MODE_OBJECT_ANY);
        if (!found)
        {
            status = -ENOENT;
            goto fail;
        }
        uint32_t type = found->type;
        drm_mode_object_put(found);
        for (uint32_t property = 0; property < frame->request.counts[object]; ++property, ++offset)
        {
            found = overlay_current.find_object(device, client, frame->request.properties[offset], DRM_MODE_OBJECT_PROPERTY);
            if (!found)
            {
                status = -ENOENT;
                goto fail;
            }
            struct drm_property *info = obj_to_property(found);
            uint64_t value = frame->request.values[offset];
            if (type == DRM_MODE_OBJECT_CONNECTOR && !strcmp(info->name, "CRTC_ID"))
            {
                frame->connector = frame->request.objects[object];
                frame->connector_property = info->base.id;
                frame->crtc = value;
            }
            else if (type == DRM_MODE_OBJECT_PLANE)
            {
                if (frame->plane && frame->plane != frame->request.objects[object]) status = -EOPNOTSUPP;
                frame->plane = frame->request.objects[object];
                if (!strcmp(info->name, "FB_ID")) framebuffer = value;
                else if (!strcmp(info->name, "IN_FENCE_FD"))
                {
                    if ((int64_t)value >= 0)
                    {
                        if (value > INT_MAX || frame->acquire) status = -EINVAL;
                        else if (!(frame->acquire = sync_file_get_fence(value))) status = -EINVAL;
                    }
                    // fd 属于 LS，不能交给其他进程；合帧时先检查保存的 GPU fence。
                    frame->request.values[offset] = (uint64_t)-1;
                }
                else if ((info->flags & DRM_MODE_PROP_BLOB) && value) status = -EOPNOTSUPP;
            }
            else if (type == DRM_MODE_OBJECT_CRTC && !strcmp(info->name, "OUT_FENCE_PTR"))
            {
                frame->fence_property = info->base.id;
                output = value;
            }
            drm_mode_object_put(found);
            if (status) goto fail;
        }
    }
    if (!frame->connector || !frame->connector_property || !frame->crtc || !frame->plane)
    {
        status = -EINVAL;
        goto fail;
    }
    struct drm_mode_object *found = overlay_current.find_object(device, client, frame->crtc, DRM_MODE_OBJECT_CRTC);
    if (!found)
    {
        status = -ENOENT;
        goto fail;
    }
    crtc = obj_to_crtc(found);
    frame->done = overlay_current.create_fence(crtc);
    drm_mode_object_put(found);
    if (!frame->done)
    {
        status = -ENOMEM;
        goto fail;
    }
    // 代理 fence 独立于 CRTC 原生时间线，由真实提交结果决定何时完成。
    frame->done->context = dma_fence_context_alloc(1);
    if (framebuffer)
    {
        frame->framebuffer = overlay_current.find_framebuffer(device, client, framebuffer);
        if (!frame->framebuffer)
        {
            status = -ENOENT;
            goto fail;
        }
    }
    else if (!frame->fence_property)
    {
        // 同步撤层没有输出指针，仍需沿用属性来跟踪实际撤层完成。
        const struct overlay_frame *previous = overlay_current.pending_count ? overlay_current.pending[0] : overlay_current.active;
        if (previous) frame->fence_property = previous->fence_property;
    }
    if (!frame->fence_property || ((arg->flags & DRM_MODE_ATOMIC_NONBLOCK) && !output))
    {
        status = -EINVAL;
        goto fail;
    }
    if (client->filp) frame->file = get_file(client->filp);
    if (output)
    {
        struct sync_file *sync = sync_file_create(frame->done);
        if (!sync)
        {
            status = -ENOMEM;
            goto fail;
        }
        int descriptor = get_unused_fd_flags(O_CLOEXEC);
        if (descriptor < 0)
        {
            fput(sync->file);
            status = descriptor;
            goto fail;
        }
        if (put_user(descriptor, (int __user *)output))
        {
            put_unused_fd(descriptor);
            fput(sync->file);
            status = -EFAULT;
            goto fail;
        }
        fd_install(descriptor, sync->file);
    }
    if (!(arg->flags & DRM_MODE_ATOMIC_NONBLOCK)) *wait = dma_fence_get(frame->done);
    overlay_current.pending[overlay_current.pending_count++] = frame;
    return 0;
fail:
    overlay_frame_put(frame, status);
    return status;
}

// 为叠加补足 core_clk 预算；没有该厂商属性的设备保持原请求。
static int overlay_clock(struct overlay_frame *frame, struct overlay_request *request, struct drm_file *client)
{
    struct drm_mode_object *object = overlay_current.find_object(frame->device, client, frame->crtc, DRM_MODE_OBJECT_CRTC);
    if (!object) return -ENOENT;
    int status = 0;
    if (!object->properties) goto out;
    struct drm_crtc *crtc = obj_to_crtc(object);
    status = drm_modeset_lock(&crtc->mutex, NULL);
    if (status) goto out;
    for (uint32_t index = 0; index < object->properties->count; ++index)
    {
        struct drm_property *property = object->properties->properties[index];
        if (strcmp(property->name, "core_clk")) continue;
        uint64_t rate = overlay_current.clock_rate;
        if (overlay_current.clock_crtc != frame->crtc || overlay_current.clock_property != property->base.id)
        {
            status = overlay_current.get_property(object, property, &rate);
            if (status) break;
        }
        // HWC 稳态请求可能省略时钟；显式给出新值时优先采用新投票。
        uint32_t offset = 0;
        for (uint32_t entry = 0; entry < request->arg.count_objs; ++entry)
            for (uint32_t item = 0; item < request->counts[entry]; ++item, ++offset)
                if (request->objects[entry] == frame->crtc && request->properties[offset] == property->base.id) rate = request->values[offset];
        // TEST_ONLY 只校验，不修改后续撤层要恢复的基线。
        if (!(request->arg.flags & DRM_MODE_ATOMIC_TEST_ONLY))
        {
            overlay_current.clock_crtc = frame->crtc;
            overlay_current.clock_property = property->base.id;
            overlay_current.clock_rate = rate;
        }
        // 以模式像素时钟作保守下限，kHz 转 Hz；撤层时直接使用原投票。
        if (frame->framebuffer && crtc->state && crtc->state->adjusted_mode.clock > 0) rate = max_t(uint64_t, rate, (uint64_t)crtc->state->adjusted_mode.clock * 1000);
        status = overlay_request_set(request, frame->crtc, property->base.id, rate, true);
        break;
    }
    drm_modeset_unlock(&crtc->mutex);
out:
    drm_mode_object_put(object);
    return status;
}

static int overlay_merge(struct drm_device *device, struct drm_mode_atomic *arg, struct drm_file *client)
{
    overlay_reap();
    struct overlay_frame *frame = overlay_current.active;
    bool pending = false;
    uint32_t pending_index = 0;
    // 前帧未完成也能领取下一张就绪帧；没有新帧时沿用最近提交的帧。
    for (; pending_index < overlay_current.pending_count; ++pending_index)
    {
        struct overlay_frame *next = overlay_current.pending[pending_index];
        if (next->committed)
        {
            frame = next;
            continue;
        }
        int ready = next->acquire ? dma_fence_get_status(next->acquire) : 1;
        if (ready < 0 && !(arg->flags & DRM_MODE_ATOMIC_TEST_ONLY))
        {
            overlay_pop_pending(pending_index);
            overlay_frame_put(next, ready);
        }
        else if (ready > 0)
        {
            frame = next;
            pending = true;
        }
        break;
    }
    if (!frame || frame->device != device) return overlay_commit(device, arg, client);
    struct overlay_request *source = kzalloc(sizeof(*source), GFP_KERNEL);
    struct overlay_request *merged = kzalloc(sizeof(*merged), GFP_KERNEL);
    int status = -ENOMEM;
    unsigned long address = 0;
    uint64_t output = 0;
    int descriptor = -1;
    uint32_t displaced_plane = 0;
    if (!source || !merged) goto fallback;
    status = overlay_request_read(source, arg);
    if (status) goto fallback;
    bool target = false;
    uint32_t offset = 0;
    // 只合入目标 CRTC；系统改接 connector 或接管 plane 时交回原生请求。
    for (uint32_t object = 0; object < source->arg.count_objs; ++object)
    {
        if (source->objects[object] == frame->crtc) target = true;
        for (uint32_t property = 0; property < source->counts[object]; ++property, ++offset)
        {
            if (source->objects[object] == frame->connector && source->properties[offset] == frame->connector_property && source->values[offset] != frame->crtc) goto fallback;
            if (source->objects[object] == frame->plane && source->values[offset])
            {
                struct drm_mode_object *found = overlay_current.find_object(device, client, source->properties[offset], DRM_MODE_OBJECT_PROPERTY);
                bool occupied = found && !strcmp(obj_to_property(found)->name, "FB_ID");
                if (found) drm_mode_object_put(found);
                // 系统给 LS plane 指定非零 FB_ID 时让出该 plane，不覆盖系统请求。
                if (occupied)
                {
                    displaced_plane = frame->plane;
                    goto fallback;
                }
            }
            if (source->objects[object] == frame->crtc && source->properties[offset] == frame->fence_property) output = source->values[offset];
        }
    }
    if (!target) goto fallback;
    struct drm_mode_get_plane plane = {.plane_id = frame->plane};
    status = overlay_current.get_plane(device, &plane, client);
    if (status) goto fallback;
    // plane 可能已指向仍在途的帧，归属判断不能只看 active。
    bool owned = !plane.fb_id || (overlay_current.active && overlay_current.active->framebuffer && plane.fb_id == overlay_current.active->framebuffer->base.id);
    for (uint32_t index = 0; !owned && index < overlay_current.pending_count; ++index)
    {
        const struct overlay_frame *queued = overlay_current.pending[index];
        owned = queued->committed && queued->framebuffer && plane.fb_id == queued->framebuffer->base.id;
    }
    // 当前 FB 已不属于 LS，也按 plane 被接管处理，避免未提交帧一直等待。
    if (!owned)
    {
        displaced_plane = frame->plane;
        goto fallback;
    }
    merged->arg = *arg;
    merged->arg.count_objs = 0;
    // connector 必须排首位，保留已验证的厂商 atomic 锁顺序约束。
    status = overlay_request_set(merged, frame->connector, frame->connector_property, frame->crtc, true);
    if (!status) status = overlay_request_copy(merged, source);
    if (!status) status = overlay_clock(frame, merged, client);
    offset = 0;
    for (uint32_t object = 0; !status && object < frame->request.arg.count_objs; ++object)
        for (uint32_t property = 0; !status && property < frame->request.counts[object]; ++property, ++offset)
            if (frame->request.objects[object] == frame->plane) status = overlay_request_set(merged, frame->plane, frame->request.properties[offset], frame->request.values[offset], true);
    if (status) goto fallback;
    // 原生 ioctl 用 copy_from_user 读取数组，副本必须映射到承载进程用户空间。
    address = vm_mmap(NULL, 0, PAGE_ALIGN(sizeof(*merged)), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    if (IS_ERR_VALUE(address))
    {
        address = 0;
        goto fallback;
    }
    // 只有真实提交的新 LS 帧需要截取完成 fence，TEST_ONLY 不消费队列。
    bool tracked = pending && !(arg->flags & DRM_MODE_ATOMIC_TEST_ONLY);
    if (tracked)
    {
        if (output && put_user(-1, (int __user *)output))
        {
            status = -EFAULT;
            goto finish;
        }
        status = overlay_request_set(merged, frame->crtc, frame->fence_property, address + offsetof(struct overlay_request, fence), true);
        if (status) goto fallback;
    }
    merged->fence = -1;
    merged->arg.objs_ptr = address + offsetof(struct overlay_request, objects);
    merged->arg.count_props_ptr = address + offsetof(struct overlay_request, counts);
    merged->arg.props_ptr = address + offsetof(struct overlay_request, properties);
    merged->arg.prop_values_ptr = address + offsetof(struct overlay_request, values);
    if (copy_to_user((void __user *)address, merged, sizeof(*merged))) goto fallback;
    status = overlay_commit(device, &merged->arg, client);
    if (status)
    {
        if (tracked)
        {
            // 原生调用期间前帧可能已出队，失败项必须按指针重新定位。
            for (uint32_t index = 0; index < overlay_current.pending_count; ++index)
                if (overlay_current.pending[index] == frame)
                {
                    overlay_pop_pending(index);
                    break;
                }
            overlay_frame_put(frame, status);
        }
        goto fallback;
    }
    if (tracked)
    {
        frame->committed = true;
        if (get_user(descriptor, (int __user *)(address + offsetof(struct overlay_request, fence)))) descriptor = -1;
        frame->submitted = descriptor >= 0 ? sync_file_get_fence(descriptor) : NULL;
        if (frame->submitted && dma_fence_add_callback(frame->submitted, &frame->finished, overlay_finished)) schedule_work(&overlay_finish);
        if (!frame->submitted)
        {
            // 已提交却无法确认完成，保留帧资源，避免提前释放扫描中的 buffer。
            status = -EPROTO;
            ls_log_always_tag("drm_overlay", "merged commit missing fence\n");
        }
        // 承载方原本请求了输出 fence 就交还 fd，否则仅保留内核 fence 引用。
        if (output && descriptor >= 0 && put_user(descriptor, (int __user *)output))
        {
            output = 0;
            status = -EFAULT;
        }
        if (!output && descriptor >= 0)
        {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 11, 0)
            close_fd(descriptor);
#else
            __close_fd(current->files, descriptor);
#endif
        }
    }
    goto finish;
fallback:
    // 融合不适用或失败时继续原系统请求，LS 的失败单独通过代理 fence 返回。
    status = overlay_commit(device, arg, client);
    // 只有真实系统提交成功才处理接管；失败或 TEST_ONLY 不应取消 LS 队列。
    if (!status && displaced_plane && !(arg->flags & DRM_MODE_ATOMIC_TEST_ONLY))
    {
        for (uint32_t index = 0; index < overlay_current.pending_count;)
        {
            struct overlay_frame *queued = overlay_current.pending[index];
            // 已提交帧仍可能被硬件读取，只取消同设备、同 plane 的未提交帧。
            if (queued->committed || queued->device != device || queued->plane != displaced_plane)
            {
                ++index;
                continue;
            }
            overlay_pop_pending(index);
            // 通过 -ENOSPC 结束代理 fence，通知用户态重选 plane。
            overlay_frame_put(queued, -ENOSPC);
        }
    }
finish:
    if (address) vm_munmap(address, PAGE_ALIGN(sizeof(*merged)));
    kfree(merged);
    kfree(source);
    return status;
}

// 入口持有资源使用引用，不增减 mm 引用或检查准入状态。
static inline void overlay_get_ref(enum overlay_ref_type ref_type)
{
    __atomic_add_fetch(&overlay_current.refs[ref_type], 1, __ATOMIC_SEQ_CST);
}

// 归还引用后不得继续访问本次引用保护的资源。
static inline void overlay_put_ref(enum overlay_ref_type ref_type)
{
    __atomic_sub_fetch(&overlay_current.refs[ref_type], 1, __ATOMIC_SEQ_CST);
}

// 控制面移除入口后等待引用排空，不能从持引用的 hook 路径调用。
static inline void overlay_wait_refs(void)
{
    for (int type = 0; type < OVERLAY_REF_COUNT; ++type)
        while (__atomic_load_n(&overlay_current.refs[type], __ATOMIC_SEQ_CST))
        {
            cpu_relax();
            cond_resched();
        }
}

static int overlay_master_hook(struct pt_regs *regs)
{
    overlay_get_ref(OVERLAY_REF_MASTER);
    int handled = 0;
    struct mm_struct *mm = __atomic_load_n(&overlay_current.mm, __ATOMIC_ACQUIRE);
    // 权限调整仅作用于登记的 LS 地址空间，其他进程保持原检查。
    if (mm && current->mm == mm)
    {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0)
        // PGZ110 5.10 实测 atomic 权限路径不经过独立 master 入口，此兼容分支改在 ioctl 层处理。
        // x3 是 flags，仅清 DRM_MASTER；handled 保持 0，继续原 ioctl 及其余权限检查。
        regs->regs[3] &= ~DRM_MASTER;
#else
        // 独立 master 入口返回 bool，通过 handled 跳过原函数并直接返回 true。
        regs->regs[0] = 1;
        handled = 1;
#endif
    }
    overlay_put_ref(OVERLAY_REF_MASTER);
    return handled;
}

static int overlay_atomic_hook(struct pt_regs *regs)
{
    overlay_get_ref(OVERLAY_REF_ATOMIC);
    struct mm_struct *mm = __atomic_load_n(&overlay_current.mm, __ATOMIC_ACQUIRE);
    int handled = 0;
    if (mm && current->mm)
    {
        struct drm_device *device = (void *)regs->regs[0];
        struct drm_mode_atomic *arg = (void *)regs->regs[1];
        struct drm_file *client = (void *)regs->regs[2];
        struct dma_fence *wait = NULL;
        int status = 0;
        // 按 mm 分流：LS 暂存，其他 mm 均作为承载方，不额外识别 HWC 进程。
        bool owner = current->mm == mm;
        if (owner && (arg->flags & DRM_MODE_ATOMIC_TEST_ONLY)) status = overlay_native(device, arg, client);
        else
        {
            if (!owner) mutex_lock(&overlay_merge_lock);
            mutex_lock(&overlay_submit_lock);
            status = owner ? overlay_stage(device, arg, client, &wait) : overlay_merge(device, arg, client);
            mutex_unlock(&overlay_submit_lock);
            if (!owner) mutex_unlock(&overlay_merge_lock);
        }
        if (wait)
        {
            // 同步撤层在解锁后等待，承载方才能进入并完成这次请求。
            long completed = dma_fence_wait_timeout(wait, true, msecs_to_jiffies(2000));
            status = completed < 0 ? completed : completed ? min(dma_fence_get_status(wait), 0) : -ETIMEDOUT;
            dma_fence_put(wait);
        }
        regs->regs[0] = status;
        handled = 1;
    }
    overlay_put_ref(OVERLAY_REF_ATOMIC);
    return handled;
}

// 与 overlay_master_hook 的版本分支保持一致：两种入口的参数和返回约定不同。
static struct hook_entry overlay_hooks[] = {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 15, 0)
    HOOK_ENTRY("drm_ioctl_kernel", overlay_master_hook),
#else
    HOOK_ENTRY("drm_is_current_master", overlay_master_hook),
#endif
    HOOK_ENTRY("drm_mode_atomic_ioctl", overlay_atomic_hook),
};

static void overlay_stop_locked(void)
{
    // 先关闭入口并排空引用，再拆除回调和帧资源。
    struct mm_struct *mm = overlay_current.mm;
    WRITE_ONCE(overlay_current.mm, NULL);
    inline_hook_remove(overlay_hooks);
    overlay_wait_refs();
    // 先移除全部回调再 cancel_work_sync，防止清理后又有回调投递工作。
    mutex_lock(&overlay_submit_lock);
    for (uint32_t index = 0; index < overlay_current.pending_count; ++index)
    {
        struct overlay_frame *frame = overlay_current.pending[index];
        if (frame->submitted) dma_fence_remove_callback(frame->submitted, &frame->finished);
    }
    mutex_unlock(&overlay_submit_lock);
    cancel_work_sync(&overlay_finish);
    mutex_lock(&overlay_submit_lock);
    for (uint32_t index = 0; index < overlay_current.pending_count; ++index) overlay_frame_put(overlay_current.pending[index], -ECANCELED);
    overlay_frame_put(overlay_current.active, 0);
    mutex_unlock(&overlay_submit_lock);
    if (mm) mmdrop(mm);
    if (overlay_current.pid) put_pid(overlay_current.pid);
    __builtin_memset(&overlay_current, 0, sizeof(overlay_current));
}

static int start_drm_overlay(struct task_struct *task, struct mm_struct *mm)
{
    if (!task || !mm) return -EINVAL;
    int status = 0;
    mutex_lock(&overlay_control_lock);
    if (overlay_current.mm == mm && overlay_current.pid == task_tgid(task)) goto out;
    overlay_stop_locked();
    overlay_current.create_fence = (void *)generic_kallsyms_lookup_name("drm_crtc_create_fence");
    overlay_current.get_plane = (void *)generic_kallsyms_lookup_name("drm_mode_getplane");
    overlay_current.get_property = (void *)generic_kallsyms_lookup_name("drm_atomic_get_property");
    overlay_current.find_object = drm_mode_object_find;
    overlay_current.find_framebuffer = drm_framebuffer_lookup;
    if (!overlay_current.create_fence || !overlay_current.get_plane || !overlay_current.get_property)
    {
        status = -ENOENT;
        overlay_stop_locked();
        goto out;
    }
    mmgrab(mm);
    overlay_current.pid = get_pid(task_tgid(task));
    status = inline_hook_install(overlay_hooks);
    if (status)
    {
        mmdrop(mm);
        overlay_stop_locked();
    }
    else
    {
        overlay_current.atomic_ioctl = (void *)(overlay_hooks[1].trampoline + TRAMP_REPLAY_INST_INDEX);
        // API 和回放入口准备完成后才发布 mm，避免入口看到半初始化上下文。
        __atomic_store_n(&overlay_current.mm, mm, __ATOMIC_RELEASE);
    }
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
