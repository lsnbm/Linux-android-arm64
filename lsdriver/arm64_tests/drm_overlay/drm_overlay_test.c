#include <linux/module.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/mman.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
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
    if (count != 1 || strcmp(hooks->target_sym, "drm_ioctl")) return -EINVAL;
    ++fixture.install_calls;
    if (fixture.fail_install == 1) return -EIO;
    entry = hooks;
    WRITE_ONCE(hooks->installed, true);
    if (fixture.install_probe) fixture.install_probe();
    return fixture.fail_install ? -EIO : 0;
}

static void test_remove(struct hook_entry *hooks, size_t count)
{
    if (count != 1) { fixture.invalid = true; return; }
    if (!READ_ONCE(hooks->installed)) return;
    WRITE_ONCE(hooks->installed, false);
    ++fixture.remove_calls;
    complete_all(&removed);
}

#define inline_hook_install(hooks) test_install(hooks, ARRAY_SIZE(hooks))
#define inline_hook_remove(hooks) test_remove(hooks, ARRAY_SIZE(hooks))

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
    if (file != &fixture.file || handler != test_native_ioctl) fixture.invalid = true;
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

static unsigned long test_resolve(const char *symbol)
{
    ++fixture.resolve_calls;
    if (fixture.missing_symbol && !strcmp(symbol, fixture.missing_symbol)) return 0;
    const struct { const char *name; unsigned long address; } symbols[] = {
        {"drm_ioctl_kernel", (unsigned long)test_ioctl_kernel},
        {"drm_ioctl_flags", (unsigned long)test_ioctl_flags},
        {"drm_mode_atomic_ioctl", (unsigned long)test_native_ioctl},
    };
    for (size_t index = 0; index < ARRAY_SIZE(symbols); ++index)
        if (!strcmp(symbol, symbols[index].name)) return symbols[index].address;
    fixture.invalid = true;
    return 0;
}

#define generic_kallsyms_lookup_name test_resolve
#include "../../kernel_render/drm_atomic_overlay.h"

#define REQUIRE(condition) do { \
    if (!(condition)) { pr_err("DRM_OVERLAY_TEST_FAIL line=%d %s\n", __LINE__, #condition); return -EINVAL; } \
} while (0)

static void test_reset(void)
{
    stop_drm_overlay(NULL);
    memset(&fixture, 0, sizeof(fixture));
    fixture.permissions = DRM_MASTER | DRM_AUTH | DRM_ROOT_ONLY | DRM_UNLOCKED;
    fixture.flags_available = true;
    entry = NULL;
    init_completion(&removed);
}

static bool test_empty(void)
{
    return !overlay_current.mm && !overlay_current.pid && !overlay_current.refs &&
           !overlay_drm_api.ioctl_kernel && !overlay_drm_api.ioctl_flags && !overlay_drm_api.mode_atomic_ioctl &&
           !overlay_hooks[0].installed && !fixture.invalid;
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
    unsigned long address = vm_mmap(NULL, 0, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    if (IS_ERR_VALUE(address)) return (long)address;
    long status = -EFAULT;
    if (!copy_to_user((void __user *)address, request, sizeof(*request)))
    {
        if (!test_dispatch(address, DRM_IOCTL_MODE_ATOMIC, &status)) status = -ENOSYS;
        if (copy_from_user(request, (void __user *)address, sizeof(*request))) status = -EFAULT;
    }
    vm_munmap(address, PAGE_SIZE);
    return status;
}

static int test_start_rollback(void)
{
    const char *symbols[] = {"drm_ioctl_kernel", "drm_ioctl_flags", "drm_mode_atomic_ioctl"};
    for (int failure = 0; failure < 5; ++failure)
    {
        test_reset();
        int references = atomic_read(&current->mm->mm_count);
        fixture.missing_symbol = failure < 3 ? symbols[failure] : NULL;
        fixture.fail_install = failure < 3 ? 0 : failure - 2;
        REQUIRE(start_drm_overlay(current, current->mm) == (failure < 3 ? -ENOENT : -EIO));
        REQUIRE(test_empty() && atomic_read(&current->mm->mm_count) == references);
        REQUIRE(fixture.resolve_calls == 3 && fixture.install_calls == (failure >= 3));
        REQUIRE(fixture.remove_calls == (failure == 4));
    }
    test_reset();
    REQUIRE(start_drm_overlay(NULL, current->mm) == -EINVAL);
    REQUIRE(start_drm_overlay(current, NULL) == -EINVAL);
    REQUIRE(!start_drm_overlay(current, current->mm));
    REQUIRE(!start_drm_overlay(current, current->mm));
    REQUIRE(fixture.install_calls == 1 && fixture.resolve_calls == 3);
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
    test_reset();
    REQUIRE(!start_drm_overlay(current, current->mm));
    unsigned long address = vm_mmap(NULL, 0, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    REQUIRE(!IS_ERR_VALUE(address));
    struct {
        struct drm_mode_atomic request;
        uint32_t objects[2], counts[2], properties[3];
        uint64_t values[3];
    } user = {
        .objects = {20, 21}, .counts = {2, 1}, .properties = {40, 41, 42},
        .values = {30, 10, 0x123456789abcdef0ULL},
    }, output;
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
    int result = 0;
    long status = -EFAULT;
    if (copy_to_user((void __user *)address, &user, sizeof(user))) result = -EFAULT;
    if (!result && (!test_dispatch(address, DRM_IOCTL_MODE_ATOMIC, &status) || status)) result = -EINVAL;
    if (!result && memcmp(&fixture.received, &user.request, sizeof(user.request))) result = -EINVAL;
    user.request.user_data ^= fixture.output_mask;
    if (!result && copy_from_user(&output, (void __user *)address, sizeof(output))) result = -EFAULT;
    if (!result && memcmp(&user, &output, sizeof(user))) result = -EINVAL;
    vm_munmap(address, PAGE_SIZE);
    REQUIRE(!result && fixture.kernel_calls == 1 && fixture.native_calls == 1);
    REQUIRE(fixture.kernel_flags == (fixture.permissions & ~DRM_MASTER));
    REQUIRE(!stop_drm_overlay(NULL) && test_empty());
    return 0;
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
    if (overlay_current.mm != current->mm || overlay_current.pid != task_tgid(current) ||
        !overlay_drm_api.ioctl_kernel || !overlay_drm_api.ioctl_flags || !overlay_drm_api.mode_atomic_ioctl) fixture.invalid = true;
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
    int references = atomic_read(&current->mm->mm_count);
    REQUIRE(!start_drm_overlay(current, current->mm));
    init_completion(&worker_done);
    overlay_get_ref();
    struct task_struct *worker = kthread_create(test_stop_worker, NULL, "drm-stop-test");
    if (IS_ERR(worker)) { overlay_put_ref(); return PTR_ERR(worker); }
    get_task_struct(worker);
    wake_up_process(worker);
    bool drained = wait_for_completion_timeout(&removed, 5 * HZ);
    bool retained = !completion_done(&worker_done) && !READ_ONCE(overlay_hooks[0].installed) &&
                    overlay_drm_api.ioctl_kernel && overlay_drm_api.ioctl_flags && overlay_drm_api.mode_atomic_ioctl &&
                    overlay_current.pid == task_tgid(current) && atomic_read(&current->mm->mm_count) == references + 1;
    overlay_put_ref();
    wait_for_completion(&worker_done);
    kthread_stop(worker);
    put_task_struct(worker);
    REQUIRE(drained && retained && !worker_status && test_empty());
    REQUIRE(atomic_read(&current->mm->mm_count) == references && !fixture.native_calls);
    return 0;
}

static int __init drm_overlay_test_init(void)
{
    const struct { const char *name; int (*run)(void); } cases[] = {
        {"start_rollback", test_start_rollback}, {"identity", test_identity},
        {"forwarding", test_forwarding}, {"native_errors", test_native_errors},
        {"uaccess", test_uaccess}, {"install_ready", test_install_ready}, {"drain_refs", test_drain_refs},
    };
    for (size_t index = 0; index < ARRAY_SIZE(cases); ++index)
    {
        int status = cases[index].run();
        if (status)
        {
            stop_drm_overlay(NULL);
            pr_err("DRM_OVERLAY_TEST_FAIL case=%s status=%d\n", cases[index].name, status);
            return status;
        }
        pr_info("DRM_OVERLAY_CASE_PASS %s\n", cases[index].name);
    }
    pr_info("DRM_OVERLAY_TEST_PASS cases=%zu hardware=not_tested\n", ARRAY_SIZE(cases));
    return 0;
}

static void __exit drm_overlay_test_exit(void) {}
module_init(drm_overlay_test_init);
module_exit(drm_overlay_test_exit);
MODULE_LICENSE("GPL");