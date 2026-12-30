#include <linux/module.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/anon_inodes.h>
#include <linux/fdtable.h>
#include <linux/workqueue.h>
#include <drm/drm_atomic.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_mode.h>

// 只替代安装设施与 DRM 调用边界，正式头文件负责身份、复制和生命周期。
#define INLINE_HOOK_FRAME_H
struct hook_entry
{
    const char *target_sym;
    int (*work_fn)(struct pt_regs *);
    bool installed;
};
#define HOOK_ENTRY(symbol, callback) {.target_sym = symbol, .work_fn = callback}

static struct hook_entry *entry;
static struct completion removed;
static struct
{
    struct file file;
    struct drm_device device;
    struct drm_file client;
    struct drm_mode_atomic received;
    unsigned int permissions;
    unsigned int kernel_flags;
    uint64_t output_mask;
    int kernel_calls;
    int kernel_error;
    int native_calls;
    int native_error;
    int check_error;
    int resolve_calls;
    int install_calls;
    int remove_calls;
    int fail_install;
    void (*install_probe)(void);
    const char *missing_symbol;
    bool flags_available;
    bool invalid;
} fixture;

static int test_install(struct hook_entry *hooks, size_t count)
{
    int status = 0;
    if (count != 3 || strcmp(hooks->target_sym, "drm_ioctl")) return -EINVAL;
    ++fixture.install_calls;
    if (fixture.fail_install == 1) return -EIO;
    entry = hooks;
    for (size_t index = 0; index < count; ++index) WRITE_ONCE(hooks[index].installed, true);
    if (fixture.install_probe) fixture.install_probe();
    if (fixture.fail_install) return -EIO;
    return status;
}

static void test_remove(struct hook_entry *hooks, size_t count)
{
    if (count != 3)
    {
        fixture.invalid = true;
        return;
    }
    if (!READ_ONCE(hooks->installed)) return;
    for (size_t index = 0; index < count; ++index) WRITE_ONCE(hooks[index].installed, false);
    ++fixture.remove_calls;
    complete_all(&removed);
}

#define inline_hook_install(hooks) test_install(hooks, ARRAY_SIZE(hooks))
#define inline_hook_remove(hooks)  test_remove(hooks, ARRAY_SIZE(hooks))

static int test_native_ioctl(struct drm_device *device, void *data, struct drm_file *client)
{
    if (device != &fixture.device || client != &fixture.client) fixture.invalid = true;
    ++fixture.native_calls;
    fixture.received = *(struct drm_mode_atomic *)data;
    ((struct drm_mode_atomic *)data)->user_data ^= fixture.output_mask;
    return fixture.native_error;
}

static long test_ioctl_kernel(struct file *file, drm_ioctl_t *handler, void *data, uint32_t flags)
{
    if (file != &fixture.file) fixture.invalid = true;
    ++fixture.kernel_calls;
    fixture.kernel_flags = flags;
    if (fixture.kernel_error) return fixture.kernel_error;
    return handler(&fixture.device, data, &fixture.client);
}

static bool test_ioctl_flags(unsigned int number, unsigned int *flags)
{
    if (number != DRM_IOCTL_NR(DRM_IOCTL_MODE_ATOMIC)) fixture.invalid = true;
    *flags = fixture.permissions;
    return fixture.flags_available;
}

static int test_get_property(struct drm_mode_object *object, struct drm_property *property, uint64_t *value)
{
    if (object->properties)
        for (int index = 0; index < object->properties->count; ++index)
            if (object->properties->properties[index] == property)
            {
                *value = object->properties->values[index];
                return 0;
            }
    return -EINVAL;
}

static int test_atomic_check(struct drm_atomic_state *state)
{
    return fixture.check_error;
}

static unsigned long test_resolve(const char *symbol)
{
    ++fixture.resolve_calls;
    if (fixture.missing_symbol && !strcmp(symbol, fixture.missing_symbol)) return 0;
    const struct
    {
        const char *name;
        unsigned long address;
    } symbols[] = {
        {"drm_ioctl_kernel", (unsigned long)test_ioctl_kernel}, {"drm_ioctl_flags", (unsigned long)test_ioctl_flags}, {"drm_mode_atomic_ioctl", (unsigned long)test_native_ioctl}, {"drm_atomic_get_property", (unsigned long)test_get_property}, {"drm_atomic_check_only", (unsigned long)test_atomic_check},
    };
    for (size_t index = 0; index < ARRAY_SIZE(symbols); ++index)
        if (!strcmp(symbol, symbols[index].name)) return symbols[index].address;
    fixture.invalid = true;
    return 0;
}

static struct drm_framebuffer *test_lookup_framebuffer;
static bool test_suppress_submission;

static struct drm_framebuffer *test_framebuffer_lookup(struct drm_device *device, struct drm_file *client, uint32_t identifier)
{
    if (!test_lookup_framebuffer || device != &fixture.device || client != &fixture.client || identifier != test_lookup_framebuffer->base.id) return NULL;
    drm_framebuffer_get(test_lookup_framebuffer);
    return test_lookup_framebuffer;
}

static bool test_schedule_submission(struct work_struct *work)
{
    return test_suppress_submission || schedule_work(work);
}

#define drm_framebuffer_lookup test_framebuffer_lookup
#define schedule_work test_schedule_submission
#define generic_kallsyms_lookup_name test_resolve
#include "../../kernel_render/drm_atomic_overlay.h"

#define REQUIRE(condition)                                                      \
    do                                                                          \
    {                                                                           \
        if (!(condition))                                                       \
        {                                                                       \
            pr_err("DRM_OVERLAY_TEST_FAIL line=%d %s\n", __LINE__, #condition); \
            return -EINVAL;                                                     \
        }                                                                       \
    } while (0)

static void test_reset(void)
{
    stop_drm_overlay(NULL);
    overlay_clock_budget = false;
    test_suppress_submission = false;
    test_lookup_framebuffer = NULL;
    memset(&fixture, 0, sizeof(fixture));
    fixture.permissions = DRM_MASTER | DRM_AUTH | DRM_ROOT_ONLY | DRM_UNLOCKED;
    fixture.flags_available = true;
    entry = NULL;
    init_completion(&removed);
}

static bool test_empty(void)
{
    return !overlay_current.mm && !overlay_current.pid && !overlay_current.refs && !overlay_drm_api.ioctl_kernel && !overlay_drm_api.ioctl_flags && !overlay_drm_api.mode_atomic_ioctl && !overlay_hooks[0].installed && !fixture.invalid;
}

static int test_dispatch(unsigned long address, unsigned int command, long *status)
{
    struct pt_regs regs;
    memset(&regs, 0x5a, sizeof(regs));
    regs.regs[0] = (uint64_t)&fixture.file;
    regs.regs[1] = command;
    regs.regs[2] = address;
    struct pt_regs expected = regs;
    int handled = entry && READ_ONCE(entry->installed) ? entry->work_fn(&regs) : 0;
    if (handled) expected.regs[0] = regs.regs[0];
    if (memcmp(&regs, &expected, sizeof(regs))) fixture.invalid = true;
    *status = (long)regs.regs[0];
    return handled;
}

static long test_submit(struct drm_mode_atomic *request)
{
    long status = 0;
    unsigned long address = vm_mmap(NULL, 0, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    if (IS_ERR_VALUE(address)) return (long)address;
    if (copy_to_user((void __user *)address, request, sizeof(*request))) status = -EFAULT;
    else
    {
        if (!test_dispatch(address, DRM_IOCTL_MODE_ATOMIC, &status)) status = -ENOSYS;
        if (copy_from_user(request, (void __user *)address, sizeof(*request))) status = -EFAULT;
    }
    vm_munmap(address, PAGE_SIZE);
    return status;
}

static int test_start_rollback(void)
{
    const char *symbols[] = {"drm_ioctl_kernel", "drm_ioctl_flags", "drm_mode_atomic_ioctl", "drm_atomic_get_property", "drm_atomic_check_only"};
    for (int failure = 0; failure < ARRAY_SIZE(symbols) + 2; ++failure)
    {
        test_reset();
        int references = atomic_read(&current->mm->mm_count);
        fixture.missing_symbol = failure < ARRAY_SIZE(symbols) ? symbols[failure] : NULL;
        fixture.fail_install = failure < ARRAY_SIZE(symbols) ? 0 : failure - ARRAY_SIZE(symbols) + 1;
        REQUIRE(start_drm_overlay(current, current->mm) == (failure < ARRAY_SIZE(symbols) ? -ENOENT : -EIO));
        REQUIRE(test_empty() && atomic_read(&current->mm->mm_count) == references);
        REQUIRE(fixture.resolve_calls == ARRAY_SIZE(symbols) && fixture.install_calls == (failure >= ARRAY_SIZE(symbols)));
        REQUIRE(fixture.remove_calls == (failure == ARRAY_SIZE(symbols) + 1));
    }
    test_reset();
    REQUIRE(start_drm_overlay(NULL, current->mm) == -EINVAL);
    REQUIRE(start_drm_overlay(current, NULL) == -EINVAL);
    REQUIRE(!start_drm_overlay(current, current->mm));
    REQUIRE(!start_drm_overlay(current, current->mm));
    REQUIRE(fixture.install_calls == 1 && fixture.resolve_calls == ARRAY_SIZE(symbols));
    REQUIRE(!stop_drm_overlay(current) && !stop_drm_overlay(NULL));
    REQUIRE(fixture.remove_calls == 1 && test_empty());
    return 0;
}

static struct completion worker_done;
static int worker_status;

static int test_foreign_worker(void *unused)
{
    long status;
    worker_status = test_dispatch(0, DRM_IOCTL_MODE_ATOMIC, &status) ? -EINVAL : stop_drm_overlay(current);
    complete(&worker_done);
    return 0;
}

static int test_identity(void)
{
    test_reset();
    REQUIRE(!start_drm_overlay(current, current->mm));
    long status;
    REQUIRE(!test_dispatch(0, DRM_IOCTL_VERSION, &status));
    struct mm_struct *owner = overlay_current.mm;
    static struct mm_struct other_mm;
    overlay_current.mm = &other_mm;
    int handled = test_dispatch(0, DRM_IOCTL_MODE_ATOMIC, &status);
    overlay_current.mm = NULL;
    handled |= test_dispatch(0, DRM_IOCTL_MODE_ATOMIC, &status);
    overlay_current.mm = owner;
    REQUIRE(!handled);
    fixture.flags_available = false;
    REQUIRE(!test_dispatch(0, DRM_IOCTL_MODE_ATOMIC, &status));
    fixture.flags_available = true;

    // 同名线程不共享会话 mm/TGID，不能提交或停止所属 LS 会话。
    init_completion(&worker_done);
    struct task_struct *worker = kthread_create(test_foreign_worker, NULL, "%s", current->comm);
    REQUIRE(!IS_ERR(worker));
    get_task_struct(worker);
    wake_up_process(worker);
    bool finished = wait_for_completion_timeout(&worker_done, 5 * HZ);
    kthread_stop(worker);
    put_task_struct(worker);
    REQUIRE(finished && !worker_status && overlay_hooks[0].installed);
    REQUIRE(!fixture.kernel_calls && !fixture.native_calls && !fixture.invalid && !overlay_current.refs);
    REQUIRE(!stop_drm_overlay(current) && test_empty());
    return 0;
}

static int test_forwarding(void)
{
    int status = 0;
    test_reset();
    REQUIRE(!start_drm_overlay(current, current->mm));
    unsigned long address = vm_mmap(NULL, 0, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    REQUIRE(!IS_ERR_VALUE(address));
    struct
    {
        struct drm_mode_atomic request;
        uint32_t objects[2], counts[2], properties[3];
        uint64_t values[3];
    } user =
        {
            .objects = {20, 21},
            .counts = {2, 1},
            .properties = {40, 41, 42},
            .values = {30, 10, 0x123456789abcdef0ULL},
        },
      output;
    user.request = (struct drm_mode_atomic){
        .flags = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT,
        .count_objs = 2,
        .objs_ptr = address + offsetof(typeof(user), objects),
        .count_props_ptr = address + offsetof(typeof(user), counts),
        .props_ptr = address + offsetof(typeof(user), properties),
        .prop_values_ptr = address + offsetof(typeof(user), values),
        .reserved = 0x10203040,
        .user_data = 0x123456789abcdef0ULL,
    };
    fixture.output_mask = 0x1357;
    long received = 0;
    if (copy_to_user((void __user *)address, &user, sizeof(user))) status = -EFAULT;
    if (!status && (!test_dispatch(address, DRM_IOCTL_MODE_ATOMIC, &received) || received)) status = -EINVAL;
    if (!status && memcmp(&fixture.received, &user.request, sizeof(user.request))) status = -EINVAL;
    user.request.user_data ^= fixture.output_mask;
    if (!status && copy_from_user(&output, (void __user *)address, sizeof(output))) status = -EFAULT;
    if (!status && memcmp(&user, &output, sizeof(user))) status = -EINVAL;
    vm_munmap(address, PAGE_SIZE);
    REQUIRE(!status && fixture.kernel_calls == 1 && fixture.native_calls == 1);
    REQUIRE(fixture.kernel_flags == (fixture.permissions & ~DRM_MASTER));
    REQUIRE(!stop_drm_overlay(NULL) && test_empty());
    return status;
}

static int test_native_errors(void)
{
    test_reset();
    REQUIRE(!start_drm_overlay(current, current->mm));
    const int errors[] = {0, -EINVAL, -EBUSY, -EDEADLK, -ENOSPC, -EIO, -EINTR};
    for (size_t index = 0; index < ARRAY_SIZE(errors); ++index)
    {
        struct drm_mode_atomic request = {.flags = DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET};
        fixture.native_error = errors[index];
        REQUIRE(test_submit(&request) == errors[index]);
        REQUIRE(fixture.native_calls == index + 1 && fixture.kernel_calls == index + 1);
        REQUIRE(request.flags == (DRM_MODE_ATOMIC_TEST_ONLY | DRM_MODE_ATOMIC_ALLOW_MODESET));
    }
    struct drm_mode_atomic request = {};
    fixture.kernel_error = -EACCES;
    REQUIRE(test_submit(&request) == -EACCES);
    REQUIRE(fixture.native_calls == ARRAY_SIZE(errors) && fixture.kernel_calls == ARRAY_SIZE(errors) + 1);
    REQUIRE(!stop_drm_overlay(NULL) && test_empty());
    return 0;
}

static int test_uaccess(void)
{
    test_reset();
    REQUIRE(!start_drm_overlay(current, current->mm));
    long status;
    REQUIRE(test_dispatch(0, DRM_IOCTL_MODE_ATOMIC, &status) && status == -EFAULT);
    REQUIRE(!fixture.kernel_calls && !fixture.native_calls);
    unsigned long address = vm_mmap(NULL, 0, PAGE_SIZE, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    REQUIRE(!IS_ERR_VALUE(address));
    fixture.output_mask = 1;
    int handled = test_dispatch(address, DRM_IOCTL_MODE_ATOMIC, &status);
    bool output_fault = handled && status == -EFAULT;
    fixture.native_error = -EIO;
    handled = test_dispatch(address, DRM_IOCTL_MODE_ATOMIC, &status);
    vm_munmap(address, PAGE_SIZE);
    REQUIRE(output_fault && handled && status == -EFAULT);
    REQUIRE(fixture.kernel_calls == 2 && fixture.native_calls == 2);
    REQUIRE(!stop_drm_overlay(NULL) && test_empty());
    return 0;
}

// 安装尚未返回时命中入口，接口和身份必须已经可用。
static void test_hook_ready(void)
{
    if (overlay_current.mm != current->mm || overlay_current.pid != task_tgid(current) || !overlay_drm_api.ioctl_kernel || !overlay_drm_api.ioctl_flags || !overlay_drm_api.mode_atomic_ioctl) fixture.invalid = true;
    long status;
    if (!test_dispatch(0, DRM_IOCTL_MODE_ATOMIC, &status) || status != -EFAULT) fixture.invalid = true;
}

static int test_install_ready(void)
{
    test_reset();
    fixture.install_probe = test_hook_ready;
    REQUIRE(!start_drm_overlay(current, current->mm) && !fixture.invalid);
    REQUIRE(!stop_drm_overlay(NULL) && test_empty());
    return 0;
}

static int test_stop_worker(void *unused)
{
    worker_status = stop_drm_overlay(NULL);
    complete(&worker_done);
    return 0;
}

static int test_drain_refs(void)
{
    test_reset();
    struct mm_struct *identity = kzalloc(sizeof(*identity), GFP_KERNEL);
    REQUIRE(identity);
    atomic_set(&identity->mm_count, 1);
    REQUIRE(!start_drm_overlay(current, identity));
    init_completion(&worker_done);
    overlay_get_ref();
    struct task_struct *worker = kthread_create(test_stop_worker, NULL, "drm-stop-test");
    if (IS_ERR(worker))
    {
        overlay_put_ref();
        return PTR_ERR(worker);
    }
    get_task_struct(worker);
    wake_up_process(worker);
    bool drained = wait_for_completion_timeout(&removed, 5 * HZ);
    bool retained = !completion_done(&worker_done) && !READ_ONCE(overlay_hooks[0].installed) && overlay_drm_api.ioctl_kernel && overlay_drm_api.ioctl_flags && overlay_drm_api.mode_atomic_ioctl && overlay_current.pid == task_tgid(current) && atomic_read(&identity->mm_count) == 2;
    overlay_put_ref();
    wait_for_completion(&worker_done);
    kthread_stop(worker);
    put_task_struct(worker);
    if (!drained || !retained || worker_status || !test_empty())
        pr_err("DRM_OVERLAY_DRAIN drained=%d retained=%d status=%d refs=%d mm=%d pid=%d api=%d installed=%d invalid=%d\n",
               drained, retained, worker_status, overlay_current.refs, !!overlay_current.mm, !!overlay_current.pid,
               !!overlay_drm_api.ioctl_kernel, overlay_hooks[0].installed, fixture.invalid);
    REQUIRE(drained && retained && !worker_status && test_empty());
    REQUIRE(atomic_read(&identity->mm_count) == 1 && !fixture.native_calls);
    kfree(identity);
    return 0;
}

static DEFINE_SPINLOCK(test_fence_lock);

static const char *test_fence_name(struct dma_fence *fence)
{
    return "drm-overlay-test";
}

static const struct dma_fence_ops test_fence_ops = {
    .get_driver_name = test_fence_name,
    .get_timeline_name = test_fence_name,
};

static struct dma_fence *test_fence_create(void)
{
    struct dma_fence *fence = kzalloc(sizeof(*fence), GFP_KERNEL);
    if (fence) dma_fence_init(fence, &test_fence_ops, &test_fence_lock, dma_fence_context_alloc(1), 1);
    return fence;
}

static struct drm_crtc test_crtc;
static struct drm_framebuffer test_framebuffer;
static const struct file_operations test_file_ops = {};

static void test_framebuffer_final_put(struct kref *reference)
{
    fixture.invalid = true;
}

static struct overlay_frame *test_frame_create(struct file *file)
{
    struct overlay_frame *frame = kzalloc(sizeof(*frame), GFP_KERNEL);
    if (!frame) return NULL;
    frame->event = kzalloc(sizeof(*frame->event), GFP_KERNEL);
    if (!frame->event)
    {
        kfree(frame);
        return NULL;
    }
    frame->event->base.fence = test_fence_create();
    if (!frame->event->base.fence)
    {
        kfree(frame->event);
        kfree(frame);
        return NULL;
    }
    spin_lock_init(&fixture.device.event_lock);
    memset(&test_crtc, 0, sizeof(test_crtc));
    test_crtc.dev = &fixture.device;
    memset(&test_framebuffer, 0, sizeof(test_framebuffer));
    kref_init(&test_framebuffer.base.refcount);
    test_framebuffer.base.free_cb = test_framebuffer_final_put;
    frame->configuration = kzalloc(sizeof(*frame->configuration), GFP_KERNEL);
    if (!frame->configuration)
    {
        drm_event_cancel_free(&fixture.device, &frame->event->base);
        kfree(frame);
        return NULL;
    }
    refcount_set(&frame->configuration->refs, 1);
    frame->configuration->file = get_file(file);
    frame->configuration->crtc = &test_crtc;
    frame->configuration->layout = &test_framebuffer;
    drm_framebuffer_get(&test_framebuffer);
    frame->framebuffer = &test_framebuffer;
    drm_framebuffer_get(frame->framebuffer);
    INIT_LIST_HEAD(&frame->link);
    INIT_WORK(&frame->complete_work, overlay_complete_work);
    refcount_set(&frame->refs, 1);
    overlay_get_ref();
    return frame;
}

static int test_queued_cancel(void)
{
    test_reset();
    REQUIRE(!start_drm_overlay(current, current->mm));
    struct file *file = anon_inode_getfile("drm-overlay-test", &test_file_ops, NULL, O_RDONLY);
    REQUIRE(!IS_ERR(file));
    struct overlay_frame *frame = test_frame_create(file);
    REQUIRE(frame);
    struct dma_fence *completion = dma_fence_get(frame->event->base.fence);
    list_add_tail(&frame->link, &overlay_queue.frames);
    overlay_queue.count = 1;
    REQUIRE(!stop_drm_overlay(NULL));
    REQUIRE(dma_fence_get_status(completion) == -ECANCELED);
    REQUIRE(!overlay_queue.count && list_empty(&overlay_queue.frames));
    REQUIRE(kref_read(&test_framebuffer.base.refcount) == 1 && file_count(file) == 1);
    dma_fence_put(completion);
    fput(file);
    REQUIRE(test_empty());
    return 0;
}

static int test_completion_forwarding(void)
{
    for (int failure = 0; failure < 2; ++failure)
    {
        test_reset();
        REQUIRE(!start_drm_overlay(current, current->mm));
        struct file *file = anon_inode_getfile("drm-overlay-test", &test_file_ops, NULL, O_RDONLY);
        REQUIRE(!IS_ERR(file));
        struct overlay_frame *frame = test_frame_create(file);
        REQUIRE(frame);
        frame->source = test_fence_create();
        REQUIRE(frame->source);
        struct dma_fence *completion = dma_fence_get(frame->event->base.fence);
        refcount_inc(&frame->refs);
        __atomic_add_fetch(&overlay_submit.inflight, 1, __ATOMIC_ACQ_REL);
        REQUIRE(!dma_fence_add_callback(frame->source, &frame->callback, overlay_frame_completed));
        REQUIRE(!dma_fence_get_status(completion));
        if (failure) dma_fence_set_error(frame->source, -EIO);
        REQUIRE(!dma_fence_signal(frame->source));
        flush_work(&frame->complete_work);
        REQUIRE(dma_fence_get_status(completion) == (failure ? -EIO : 1));
        overlay_frame_put(frame);
        REQUIRE(kref_read(&test_framebuffer.base.refcount) == 1 && file_count(file) == 1);
        dma_fence_put(completion);
        fput(file);
        REQUIRE(!stop_drm_overlay(NULL) && test_empty());
    }
    return 0;
}

static struct drm_pending_vblank_event *test_committed_event;
static int test_commit_error;

static int test_device_commit(struct drm_device *device, struct drm_atomic_state *state, bool nonblock)
{
    if (test_commit_error) return test_commit_error;
    test_committed_event = state->crtcs[0].new_state->event;
    return 0;
}

static const struct drm_mode_config_funcs test_mode_funcs = {
    .atomic_commit = test_device_commit,
};

static int test_commit_event_ownership(void)
{
    int status = 0;
    static struct drm_plane plane = {.dev = &fixture.device, .base = {.id = 132}};
    for (int scenario = 0; scenario < 8; ++scenario)
    {
        test_reset();
        REQUIRE(!start_drm_overlay(current, current->mm));
        struct file *file = anon_inode_getfile("drm-overlay-test", &test_file_ops, NULL, O_RDONLY);
        REQUIRE(!IS_ERR(file));
        struct overlay_frame *frame = test_frame_create(file);
        REQUIRE(frame);
        frame->configuration->plane = &plane;
        struct dma_fence *completion = dma_fence_get(frame->event->base.fence);
        struct drm_crtc_state crtc_state = {.crtc = &test_crtc, .active = true};
        struct __drm_crtcs_state crtcs[1] = {{.ptr = &test_crtc, .state = &crtc_state, .new_state = &crtc_state}};
        struct drm_atomic_state state = {.dev = &fixture.device, .crtcs = crtcs};
        fixture.device.mode_config.num_crtc = 1;
        fixture.device.mode_config.funcs = &test_mode_funcs;
        bool system_event = scenario & 1;
        test_commit_error = scenario >= 2 && scenario < 4 ? -EIO : 0;
        fixture.check_error = scenario >= 6 ? -EDEADLK : scenario >= 4 ? -EINVAL : 0;
        test_committed_event = NULL;
        struct drm_pending_vblank_event *original = NULL;
        if (system_event)
        {
            original = kzalloc(sizeof(*original), GFP_KERNEL);
            REQUIRE(original);
            original->base.fence = test_fence_create();
            REQUIRE(original->base.fence);
            crtc_state.event = original;
        }
        refcount_inc(&frame->refs);
        status = overlay_commit_frame(&state, frame, true);
        REQUIRE(status == (fixture.check_error ? fixture.check_error : test_commit_error));
        REQUIRE(!dma_fence_get_status(completion));
        if (!status)
        {
            REQUIRE(test_committed_event && (!system_event || test_committed_event == original));
            drm_send_event(&fixture.device, &test_committed_event->base);
            flush_work(&frame->complete_work);
            REQUIRE(dma_fence_get_status(completion) == 1);
        }
        else
        {
            REQUIRE(crtc_state.event == original && !frame->source && frame->event);
            if (original) drm_event_cancel_free(&fixture.device, &original->base);
            overlay_finish_frame(frame, status);
            REQUIRE(dma_fence_get_status(completion) == status);
        }
        overlay_frame_put(frame);
        overlay_set_owned(NULL, NULL);
        REQUIRE(kref_read(&test_framebuffer.base.refcount) == 1 && file_count(file) == 1);
        dma_fence_put(completion);
        fput(file);
        REQUIRE(!stop_drm_overlay(NULL) && test_empty());
        status = 0;
    }
    return status;
}

struct test_perf_state
{
    struct drm_crtc_state base;
    uint64_t values[7];
    int error;
};

static int test_perf_get(struct drm_crtc *crtc, const struct drm_crtc_state *state, struct drm_property *property, uint64_t *value)
{
    const struct test_perf_state *performance = container_of(state, struct test_perf_state, base);
    *value = performance->values[property->base.id];
    return performance->error;
}

static int test_perf_set(struct drm_crtc *crtc, struct drm_crtc_state *state, struct drm_property *property, uint64_t value)
{
    struct test_perf_state *performance = container_of(state, struct test_perf_state, base);
    performance->values[property->base.id] = value;
    return performance->error;
}

static const struct drm_crtc_funcs test_perf_funcs = {
    .atomic_get_property = test_perf_get,
    .atomic_set_property = test_perf_set,
};

static int test_clock_budget(void)
{
    test_reset();
    static struct drm_object_properties object_properties;
    static struct drm_property properties[7];
    const char *names[] = {"core_clk", "core_ab", "core_ib", "llcc_ab", "llcc_ib", "dram_ab", "dram_ib"};
    uint64_t limits[] = {0, 2000000000};
    static struct drm_plane plane = {.dev = &fixture.device};
    static struct drm_crtc crtc = {.dev = &fixture.device, .funcs = &test_perf_funcs};
    struct test_perf_state performance = {.base = {.crtc = &crtc, .active = true, .plane_mask = 1, .adjusted_mode = {.clock = 120000, .hdisplay = 1000, .vdisplay = 1000, .htotal = 1000, .vtotal = 1000}}};
    struct __drm_crtcs_state crtcs[] = {{.ptr = &crtc, .state = &performance.base, .new_state = &performance.base}};
    struct drm_atomic_state state = {.dev = &fixture.device, .crtcs = crtcs};
    fixture.device.mode_config.num_crtc = 1;
    crtc.base.properties = &object_properties;
    object_properties.count = ARRAY_SIZE(properties);
    for (size_t index = 0; index < ARRAY_SIZE(properties); ++index)
    {
        properties[index].base.id = index;
        strscpy(properties[index].name, names[index], sizeof(properties[index].name));
        properties[index].flags = DRM_MODE_PROP_RANGE;
        properties[index].num_values = ARRAY_SIZE(limits);
        properties[index].values = limits;
        object_properties.properties[index] = &properties[index];
    }
    for (unsigned int enabled = 0; enabled <= 1; ++enabled)
    {
        overlay_clock_budget = enabled;
        for (size_t index = 0; index < ARRAY_SIZE(properties); ++index) performance.values[index] = 60000000;
        for (int repetition = 0; repetition < 2; ++repetition)
        {
            REQUIRE(!overlay_update_clock(&state, &plane));
            REQUIRE(performance.values[0] == (enabled ? 120000000 : 60000000));
            for (size_t index = 1; index < ARRAY_SIZE(properties); ++index) REQUIRE(performance.values[index] == 60000000);
        }
    }
    limits[1] = 100000000;
    performance.values[0] = 60000000;
    REQUIRE(!overlay_update_clock(&state, &plane) && performance.values[0] == 100000000);
    performance.base.plane_mask = 0;
    REQUIRE(!overlay_update_clock(&state, &plane) && performance.values[0] == 60000000);
    for (size_t index = 1; index < ARRAY_SIZE(properties); ++index) REQUIRE(performance.values[index] == 60000000);
    performance.base.plane_mask = 1;
    performance.values[0] = 80000000;
    REQUIRE(!overlay_update_clock(&state, &plane) && performance.values[0] == 100000000);
    overlay_clock_budget = false;
    REQUIRE(!overlay_update_clock(&state, &plane) && performance.values[0] == 80000000);
    overlay_clock_budget = true;
    performance.values[0] = 60000000;
    REQUIRE(!overlay_update_clock(&state, NULL) && performance.values[0] == 60000000);
    performance.error = -EIO;
    REQUIRE(overlay_update_clock(&state, &plane) == -EIO);
    overlay_clock_budget = false;
    return 0;
}

static int test_request_snapshot(void)
{
    int status = 0;
    test_reset();
    unsigned long address = vm_mmap(NULL, 0, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    REQUIRE(!IS_ERR_VALUE(address));
    struct
    {
        uint32_t objects[3], counts[3], properties[13];
        uint64_t values[13];
    } input = {.objects = {69, 132, 205}, .counts = {1, 11, 1}, .properties = {12}, .values = {205}};
    input.properties[12] = 14;
    input.values[12] = address + 512;
    struct drm_mode_atomic request = {.flags = DRM_MODE_ATOMIC_NONBLOCK, .count_objs = 3,
        .objs_ptr = address + offsetof(typeof(input), objects), .count_props_ptr = address + offsetof(typeof(input), counts),
        .props_ptr = address + offsetof(typeof(input), properties), .prop_values_ptr = address + offsetof(typeof(input), values)};
    struct overlay_request context = {};
    status = copy_to_user((void __user *)address, &input, sizeof(input)) ? -EFAULT : overlay_capture_request(&context, &request);
    bool valid = !status && context.objects[0] == 69 && context.objects[1] == 132 && context.objects[2] == 205 &&
        context.properties[0] == 12 && context.values[0] == 205 && context.properties[12] == 14 &&
        context.values[12] == address + 512 && context.count == 13;
    request.reserved = 1;
    valid = valid && overlay_capture_request(&context, &request) == -EINVAL;
    request.reserved = 0;
    request.prop_values_ptr = 0;
    valid = valid && overlay_capture_request(&context, &request) == -EFAULT;
    request.prop_values_ptr = address + offsetof(typeof(input), values);
    request.flags = 0;
    request.count_objs = 2;
    input.counts[1] = 2;
    REQUIRE(!copy_to_user((void __user *)address, &input, sizeof(input)));
    valid = valid && !overlay_capture_request(&context, &request) && context.count == 3 && !context.objects[2];
    input.values[1] = 101;
    REQUIRE(!copy_to_user((void __user *)address, &input, sizeof(input)));
    valid = valid && overlay_capture_request(&context, &request) == -EINVAL;
    vm_munmap(address, PAGE_SIZE);
    REQUIRE(valid);
    return status;
}

static int test_fast_queue(void)
{
    test_reset();
    REQUIRE(!start_drm_overlay(current, current->mm));
    struct file *file = anon_inode_getfile("drm-fast-test", &test_file_ops, NULL, O_RDONLY);
    REQUIRE(!IS_ERR(file));
    unsigned long address = vm_mmap(NULL, 0, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    REQUIRE(!IS_ERR_VALUE(address));
    static struct drm_plane plane;
    static struct drm_property properties[4];
    static struct drm_property plane_properties[10];
    static struct drm_object_properties plane_object_properties;
    memset(&test_framebuffer, 0, sizeof(test_framebuffer));
    kref_init(&test_framebuffer.base.refcount);
    test_framebuffer.base.free_cb = test_framebuffer_final_put;
    test_framebuffer.base.id = 101;
    test_framebuffer.width = test_framebuffer.height = 100;
    test_lookup_framebuffer = &test_framebuffer;
    spin_lock_init(&fixture.device.event_lock);
    memset(&test_crtc, 0, sizeof(test_crtc));
    test_crtc.dev = &fixture.device;
    test_crtc.base.id = 205;
    plane.dev = &fixture.device;
    plane.base.id = 132;
    for (size_t index = 0; index < ARRAY_SIZE(properties); ++index) properties[index].base.id = 10 + index;
    fixture.device.mode_config.prop_fb_id = &properties[0];
    fixture.device.mode_config.prop_crtc_id = &properties[1];
    fixture.device.mode_config.prop_in_fence_fd = &properties[2];
    fixture.device.mode_config.prop_out_fence_ptr = &properties[3];
    fixture.client.atomic = true;
    struct overlay_request_context request = {.file = file, .atomic = {.flags = DRM_MODE_ATOMIC_NONBLOCK}, .binding = {.objects = {69, 132, 205}, .count = 13}};
    request.binding.properties[0] = 11;
    request.binding.properties[12] = 13;
    for (uint32_t index = 1; index < 12; ++index) request.binding.properties[index] = index <= 3 ? 9 + index : 50 + index;
    request.binding.values[0] = 205;
    request.binding.values[1] = 101;
    request.binding.values[2] = 205;
    request.binding.values[3] = (uint64_t)-1;
    request.binding.values[12] = address;
    struct drm_plane_state plane_state = {.plane = &plane, .crtc = &test_crtc, .fb = &test_framebuffer};
    plane.state = &plane_state;
    plane.base.properties = &plane_object_properties;
    plane_object_properties.count = ARRAY_SIZE(plane_properties);
    for (size_t index = 0; index < ARRAY_SIZE(plane_properties); ++index)
    {
        plane_properties[index].base.id = request.binding.properties[index + 2];
        plane_properties[index].flags = DRM_MODE_PROP_RANGE;
        plane_object_properties.properties[index] = &plane_properties[index];
        plane_object_properties.values[index] = request.binding.values[index + 2];
    }
    plane_properties[9].flags = DRM_MODE_PROP_BLOB;
    struct __drm_planes_state planes[] = {{.ptr = &plane, .state = &plane_state, .new_state = &plane_state}};
    struct __drm_crtcs_state crtcs[] = {{}};
    struct drm_atomic_state state = {.dev = &fixture.device, .planes = planes, .crtcs = crtcs};
    fixture.device.mode_config.num_total_plane = 1;
    REQUIRE(!overlay_prepare_native(&state, &request) && request.configuration);
    REQUIRE(!request.configuration->binding.values[1] && !request.configuration->binding.values[3] && !request.configuration->binding.values[12]);
    overlay_set_owned(request.configuration, &test_framebuffer);
    overlay_configuration_put(request.configuration);
    request.configuration = NULL;
    REQUIRE(overlay_queue.configuration && file_count(file) == 2 && kref_read(&test_framebuffer.base.refcount) == 3);
    struct drm_plane_state detached = {.plane = &plane};
    planes[0].state = planes[0].new_state = &detached;
    request.atomic.flags = 0;
    REQUIRE(!overlay_prepare_native(&state, &request));
    plane_state.fb = NULL;
    REQUIRE(overlay_prepare_native(&state, &request) == -ESTALE);
    plane_state.fb = &test_framebuffer;
    struct file *owner = request.file;
    request.file = &fixture.file;
    REQUIRE(overlay_prepare_native(&state, &request) == -ESTALE);
    request.file = owner;
    planes[0].state = planes[0].new_state = &plane_state;
    request.atomic.flags = DRM_MODE_ATOMIC_TEST_ONLY;
    request.atomic.user_data = DRM_OVERLAY_COORDINATED;
    struct overlay_configuration *before_test = overlay_queue.configuration;
    REQUIRE(!overlay_handle_ioctl(&fixture.device, &request, &fixture.client));
    REQUIRE(overlay_queue.configuration == before_test && overlay_queue.framebuffer == &test_framebuffer);
    request.atomic.flags = DRM_MODE_ATOMIC_NONBLOCK;
    overlay_submit.period_ns = 6944444;
    overlay_submit.completed_ns = 100000000;
    REQUIRE(overlay_submit_deadline(100500000) == 100868055);
    REQUIRE(overlay_submit_deadline(101000000) == 101000000);
    overlay_submit.completed_ns = ktime_get_ns();
    test_suppress_submission = true;
    struct drm_modeset_acquire_ctx acquire;
    drm_modeset_acquire_init(&acquire, 0);
    state.acquire_ctx = &acquire;
    for (int result = 0; result < 2; ++result)
    {
        REQUIRE(!overlay_fast_ioctl(&fixture.device, &request, &fixture.client));
        int descriptor = -1;
        REQUIRE(!get_user(descriptor, (int __user *)address) && descriptor >= 0);
        struct dma_fence *fence = sync_file_get_fence(descriptor);
        REQUIRE(fence && !dma_fence_get_status(fence));
        struct overlay_frame *frame = overlay_peek_frame();
        REQUIRE(frame && overlay_take_frame(frame));
        REQUIRE(!overlay_apply_frame(&state, frame));
        frame->configuration->binding.values[11] = 1;
        REQUIRE(overlay_apply_frame(&state, frame) == -ESTALE);
        frame->configuration->binding.values[11] = 0;
        plane_object_properties.values[9] = 1;
        REQUIRE(overlay_apply_frame(&state, frame) == -ESTALE);
        plane_object_properties.values[9] = 0;
        overlay_finish_frame(frame, result ? -EIO : 0);
        overlay_frame_put(frame);
        REQUIRE(dma_fence_get_status(fence) == (result ? -EIO : 1));
        dma_fence_put(fence);
        REQUIRE(!close_fd(descriptor));
    }
    drm_modeset_drop_locks(&acquire);
    drm_modeset_acquire_fini(&acquire);
    state.acquire_ctx = NULL;
    request.binding.values[4] = 1;
    REQUIRE(overlay_fast_ioctl(&fixture.device, &request, &fixture.client) == 1);
    request.binding.values[4] = 0;
    request.binding.values[3] = INT_MAX;
    REQUIRE(overlay_fast_ioctl(&fixture.device, &request, &fixture.client) == -EINVAL);
    request.binding.values[3] = (uint64_t)-1;
    request.binding.values[12] = 0x1000;
    REQUIRE(overlay_fast_ioctl(&fixture.device, &request, &fixture.client) == -EFAULT);
    request.binding.values[12] = address;
    REQUIRE(!overlay_fast_ioctl(&fixture.device, &request, &fixture.client));
    int retired_descriptor = -1;
    REQUIRE(!get_user(retired_descriptor, (int __user *)address));
    struct overlay_frame *retired = overlay_peek_frame();
    REQUIRE(retired && overlay_take_frame(retired));
    REQUIRE(!overlay_prepare_native(&state, &request) && request.configuration);
    overlay_set_owned(request.configuration, &test_framebuffer);
    overlay_configuration_put(request.configuration);
    request.configuration = NULL;
    REQUIRE(retired->configuration != overlay_queue.configuration && file_count(file) == 3);
    overlay_finish_frame(retired, -ESTALE);
    overlay_frame_put(retired);
    struct dma_fence *retired_fence = sync_file_get_fence(retired_descriptor);
    REQUIRE(retired_fence && dma_fence_get_status(retired_fence) == -ESTALE);
    dma_fence_put(retired_fence);
    REQUIRE(!close_fd(retired_descriptor) && file_count(file) == 2);
    int descriptors[4];
    for (size_t index = 0; index < ARRAY_SIZE(descriptors); ++index)
    {
        REQUIRE(!overlay_fast_ioctl(&fixture.device, &request, &fixture.client));
        REQUIRE(!get_user(descriptors[index], (int __user *)address));
    }
    REQUIRE(overlay_fast_ioctl(&fixture.device, &request, &fixture.client) == -EBUSY);
    int failed_descriptor = 0;
    REQUIRE(!get_user(failed_descriptor, (int __user *)address) && failed_descriptor == -1);
    REQUIRE(!stop_drm_overlay(NULL) && test_empty());
    for (size_t index = 0; index < ARRAY_SIZE(descriptors); ++index)
    {
        struct dma_fence *fence = sync_file_get_fence(descriptors[index]);
        REQUIRE(fence && dma_fence_get_status(fence) == -ECANCELED);
        dma_fence_put(fence);
        REQUIRE(!close_fd(descriptors[index]));
    }
    REQUIRE(file_count(file) == 1 && kref_read(&test_framebuffer.base.refcount) == 1);
    vm_munmap(address, PAGE_SIZE);
    fput(file);
    test_suppress_submission = false;
    test_lookup_framebuffer = NULL;
    return 0;
}

static int __init drm_overlay_test_init(void)
{
    int status = 0;
    const struct
    {
        const char *name;
        int (*run)(void);
    } cases[] = {
        {"start_rollback", test_start_rollback}, {"identity", test_identity}, {"forwarding", test_forwarding}, {"native_errors", test_native_errors}, {"uaccess", test_uaccess}, {"install_ready", test_install_ready}, {"drain_refs", test_drain_refs}, {"queued_cancel", test_queued_cancel}, {"completion_forwarding", test_completion_forwarding}, {"commit_event_ownership", test_commit_event_ownership}, {"clock_budget", test_clock_budget}, {"request_snapshot", test_request_snapshot}, {"fast_queue", test_fast_queue},
    };
    for (size_t index = 0; index < ARRAY_SIZE(cases); ++index)
    {
        status = cases[index].run();
        if (status)
        {
            stop_drm_overlay(NULL);
            pr_err("DRM_OVERLAY_TEST_FAIL case=%s status=%d\n", cases[index].name, status);
            return status;
        }
        pr_info("DRM_OVERLAY_CASE_PASS %s\n", cases[index].name);
    }
    pr_info("DRM_OVERLAY_TEST_PASS cases=%zu hardware=not_tested\n", ARRAY_SIZE(cases));
    return status;
}

static void __exit drm_overlay_test_exit(void)
{
}
module_init(drm_overlay_test_init);
module_exit(drm_overlay_test_exit);
MODULE_LICENSE("GPL");