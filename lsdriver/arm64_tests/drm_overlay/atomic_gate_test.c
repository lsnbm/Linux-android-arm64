#include <linux/module.h>
#include <linux/mm.h>
#include <linux/ptrace.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>

#define INLINE_HOOK_FRAME_H
#define TRAMP_REPLAY_INST_INDEX 57
#define ls_log_always_tag(tag, format, ...) pr_err(format, ##__VA_ARGS__)
static unsigned long generic_kallsyms_lookup_name(const char *name)
{
    return 1;
}
struct hook_entry
{
    const char *target_sym;
    int (*work_fn)(struct pt_regs *);
    bool installed;
    uint32_t *trampoline;
};
#define HOOK_ENTRY(symbol, callback) {.target_sym = symbol, .work_fn = callback}

static struct hook_entry *hooks;
static uint32_t test_trampoline[TRAMP_REPLAY_INST_INDEX + 1];
static struct
{
    struct drm_device device;
    struct drm_file client;
    uint32_t permissions;
    uint32_t flags;
    int calls;
    int check_error;
    int install_error;
    int denied;
    int handled;
    const char *missing;
} fixture;

static int test_install(struct hook_entry *entries, size_t count)
{
    if (count != 2 || strcmp(entries[0].target_sym, "drm_is_current_master") || strcmp(entries[1].target_sym, "drm_mode_atomic_ioctl")) return -EINVAL;
    hooks = entries;
    for (size_t index = 0; index < count; ++index)
    {
        if (fixture.missing && !strcmp(entries[index].target_sym, fixture.missing)) return -ENOENT;
        entries[index].trampoline = test_trampoline;
        entries[index].installed = true;
    }
    return fixture.install_error;
}

static void test_remove(struct hook_entry *entries, size_t count)
{
    for (size_t index = 0; index < count; ++index) entries[index].installed = false;
}

static int test_native(struct drm_device *device, void *data, struct drm_file *client)
{
    struct drm_mode_atomic *request = data;
    ++fixture.calls;
    fixture.flags = request->flags;
    if (fixture.check_error)
    {
        int status = fixture.check_error;
        fixture.check_error = 0;
        return status;
    }
    return 0;
}

#define inline_hook_install(entries) test_install(entries, ARRAY_SIZE(entries))
#define inline_hook_remove(entries) test_remove(entries, ARRAY_SIZE(entries))
#include "../../kernel_render/drm_atomic_overlay.h"

#define REQUIRE(condition) do { if (!(condition)) { pr_err("DRM_OVERLAY_TEST_FAIL line=%d %s\n", __LINE__, #condition); return -EINVAL; } } while (0)

static void test_reset(void)
{
    stop_drm_overlay(NULL);
    memset(&fixture, 0, sizeof(fixture));
}

static int test_submit(uint32_t flags, bool owner)
{
    struct drm_mode_atomic request = {.flags = flags, .user_data = 0x4c5344524d434f31ULL};
    const struct drm_mode_atomic original_request = request;
    struct pt_regs regs = {};
    regs.regs[0] = (uint64_t)&fixture.client;
    regs.regs[1] = 0x1234;
    regs.regs[3] = 0x5678;
    struct pt_regs expected = regs;
    static struct mm_struct foreign_mm;
    struct mm_struct *original = overlay_current.mm;
    if (!owner) overlay_current.mm = &foreign_mm;
    int calls = fixture.calls;
    fixture.handled = overlay_master_hook(&regs);
    overlay_current.mm = original;
    if (fixture.handled) expected.regs[0] = 1;
    if (fixture.calls != calls || memcmp(&regs, &expected, sizeof(regs))) return -EPROTO;
    fixture.permissions = DRM_MASTER | DRM_AUTH | DRM_UNLOCKED;
    int status = -EACCES;
    if (!(fixture.denied & (fixture.permissions & ~DRM_MASTER)) && (!(fixture.denied & DRM_MASTER) || (fixture.handled && regs.regs[0])))
        status = test_native(&fixture.device, &request, &fixture.client);
    if (memcmp(&request, &original_request, sizeof(request))) status = -EPROTO;
    return status;
}

static int test_start(void)
{
    const char *symbols[] = {"drm_is_current_master", "drm_mode_atomic_ioctl"};
    for (size_t index = 0; index <= ARRAY_SIZE(symbols); ++index)
    {
        test_reset();
        fixture.missing = index < ARRAY_SIZE(symbols) ? symbols[index] : NULL;
        fixture.install_error = index == ARRAY_SIZE(symbols) ? -EIO : 0;
        REQUIRE(start_drm_overlay(current, current->mm) == (fixture.install_error ? -EIO : -ENOENT));
        REQUIRE(!overlay_current.mm && !overlay_current.pid && !hooks[0].installed);
    }
    test_reset();
    REQUIRE(start_drm_overlay(NULL, current->mm) == -EINVAL);
    REQUIRE(!start_drm_overlay(current, current->mm));
    REQUIRE(!start_drm_overlay(current, current->mm));
    REQUIRE(overlay_current.create_fence && overlay_current.get_plane && overlay_current.get_property && overlay_current.find_object && overlay_current.find_framebuffer && overlay_current.atomic_ioctl);
    REQUIRE(!stop_drm_overlay(current) && !overlay_current.mm && !overlay_current.pid && !overlay_current.refs[OVERLAY_REF_MASTER]);
    REQUIRE(!overlay_current.create_fence && !overlay_current.get_plane && !overlay_current.get_property && !overlay_current.find_object && !overlay_current.find_framebuffer && !overlay_current.atomic_ioctl);
    return 0;
}

static int test_permissions(void)
{
    test_reset();
    REQUIRE(!start_drm_overlay(current, current->mm));
    fixture.denied = DRM_MASTER;
    REQUIRE(!test_submit(DRM_MODE_ATOMIC_TEST_ONLY, true));
    REQUIRE(fixture.handled && fixture.flags == DRM_MODE_ATOMIC_TEST_ONLY);
    REQUIRE(fixture.permissions == (DRM_MASTER | DRM_AUTH | DRM_UNLOCKED));
    REQUIRE(!overlay_current.refs[OVERLAY_REF_MASTER]);
    REQUIRE(!test_submit(DRM_MODE_ATOMIC_NONBLOCK, true));
    REQUIRE(fixture.handled && fixture.flags == DRM_MODE_ATOMIC_NONBLOCK);
    REQUIRE(!overlay_current.refs[OVERLAY_REF_MASTER]);
    int calls = fixture.calls;
    REQUIRE(test_submit(DRM_MODE_ATOMIC_NONBLOCK, false) == -EACCES);
    REQUIRE(!fixture.handled && fixture.calls == calls && (fixture.permissions & DRM_MASTER));
    fixture.denied = DRM_AUTH;
    REQUIRE(test_submit(DRM_MODE_ATOMIC_NONBLOCK, true) == -EACCES);
    REQUIRE(fixture.handled && fixture.calls == calls && (fixture.permissions & DRM_AUTH));
    fixture.denied = 0;
    fixture.check_error = -ENOSPC;
    REQUIRE(test_submit(DRM_MODE_ATOMIC_NONBLOCK, true) == -ENOSPC);
    REQUIRE(fixture.handled && fixture.calls == calls + 1);
    REQUIRE(!test_submit(DRM_MODE_ATOMIC_NONBLOCK, false));
    REQUIRE(!fixture.handled && fixture.calls == calls + 2);
    struct pt_regs regs = {};
    regs.regs[0] = 0x1234;
    regs.regs[1] = 0x5678;
    regs.regs[2] = 0x5678;
    regs.regs[3] = DRM_MASTER | DRM_AUTH | DRM_UNLOCKED;
    struct pt_regs expected = regs;
    struct mm_struct *registered = overlay_current.mm;
    overlay_current.mm = NULL;
    REQUIRE(!overlay_master_hook(&regs) && !memcmp(&regs, &expected, sizeof(regs)));
    overlay_current.mm = registered;
    expected.regs[0] = 1;
    REQUIRE(overlay_master_hook(&regs) == 1 && !memcmp(&regs, &expected, sizeof(regs)));
    REQUIRE(!overlay_current.refs[OVERLAY_REF_MASTER]);
    REQUIRE(!stop_drm_overlay(NULL) && !overlay_current.refs[OVERLAY_REF_MASTER]);
    struct overlay_request *request = kzalloc(sizeof(*request), GFP_KERNEL);
    REQUIRE(request);
    REQUIRE(!overlay_request_set(request, 69, 11, 205, true));
    REQUIRE(!overlay_request_set(request, 97, 12, 100, true));
    REQUIRE(!overlay_request_set(request, 205, 13, 1234, true));
    REQUIRE(!overlay_request_set(request, 97, 14, 205, true));
    REQUIRE(request->arg.count_objs == 3 && request->property_count == 4);
    REQUIRE(request->objects[0] == 69 && request->objects[1] == 97 && request->objects[2] == 205);
    REQUIRE(request->counts[0] == 1 && request->counts[1] == 2 && request->counts[2] == 1);
    REQUIRE(request->properties[3] == 13 && request->values[3] == 1234);
    REQUIRE(!overlay_request_set(request, 97, 12, 101, false) && request->values[1] == 100);
    REQUIRE(!overlay_request_set(request, 97, 12, 101, true) && request->values[1] == 101);
    for (uint32_t property = 15; request->property_count < OVERLAY_PROPERTIES; ++property)
        REQUIRE(!overlay_request_set(request, 97, property, property, true));
    REQUIRE(overlay_request_set(request, 97, 9999, 1, true) == -E2BIG);
    REQUIRE(request->property_count == OVERLAY_PROPERTIES && request->arg.count_objs == 3);
    kfree(request);
    return 0;
}

static struct
{
    struct drm_mode_object connector;
    struct drm_plane plane;
    struct drm_crtc crtc;
    struct drm_crtc_state state;
    struct drm_object_properties crtc_properties;
    struct drm_property properties[7];
    struct drm_framebuffer buffers[2];
    struct dma_fence *completion;
    uint32_t current_framebuffer;
    uint32_t merged_framebuffer;
    bool fail_merge;
    bool complete_previous;
} display;

static const char *test_fence_name(struct dma_fence *fence)
{
    return "drm_overlay_test";
}

static const struct dma_fence_ops test_fence_ops = {
    .get_driver_name = test_fence_name,
    .get_timeline_name = test_fence_name,
};

static struct dma_fence *test_create_fence(struct drm_crtc *crtc)
{
    struct dma_fence *fence = kzalloc(sizeof(*fence), GFP_KERNEL);
    if (fence) dma_fence_init(fence, &test_fence_ops, &crtc->fence_lock, dma_fence_context_alloc(1), 1);
    return fence;
}

static struct drm_mode_object *test_find_object(struct drm_device *device, struct drm_file *client, uint32_t id, uint32_t type)
{
    struct drm_mode_object *object = NULL;
    if (id == 69) object = &display.connector;
    else if (id == 97) object = &display.plane.base;
    else if (id == 205) object = &display.crtc.base;
    else if (id >= 11 && id < 18) object = &display.properties[id - 11].base;
    return object && (!type || object->type == type) ? object : NULL;
}

static struct drm_framebuffer *test_find_framebuffer(struct drm_device *device, struct drm_file *client, uint32_t id)
{
    return id >= 100 && id < 102 ? &display.buffers[id - 100] : NULL;
}

static int test_get_plane(struct drm_device *device, void *data, struct drm_file *client)
{
    struct drm_mode_get_plane *plane = data;
    plane->fb_id = display.current_framebuffer;
    plane->crtc_id = 205;
    return 0;
}

static int test_get_property(struct drm_mode_object *object, struct drm_property *property, uint64_t *value)
{
    *value = 300000000;
    return 0;
}

static int test_clock_budget(void)
{
    struct overlay_frame *frame = kzalloc(sizeof(*frame), GFP_KERNEL);
    struct overlay_request *request = kzalloc(sizeof(*request), GFP_KERNEL);
    REQUIRE(frame && request);
    frame->device = &fixture.device;
    frame->crtc = 205;
    frame->framebuffer = &display.buffers[0];
    REQUIRE(!overlay_clock(frame, request, &fixture.client));
    REQUIRE(request->values[0] == 550000000 && overlay_current.clock_rate == 300000000);
    request->values[0] = 700000000;
    request->arg.flags = DRM_MODE_ATOMIC_TEST_ONLY;
    REQUIRE(!overlay_clock(frame, request, &fixture.client));
    REQUIRE(request->values[0] == 700000000 && overlay_current.clock_rate == 300000000);
    request->arg.flags = 0;
    REQUIRE(!overlay_clock(frame, request, &fixture.client));
    REQUIRE(request->values[0] == 700000000 && overlay_current.clock_rate == 700000000);
    request->values[0] = 300000000;
    REQUIRE(!overlay_clock(frame, request, &fixture.client));
    REQUIRE(request->values[0] == 550000000 && overlay_current.clock_rate == 300000000);
    memset(request, 0, sizeof(*request));
    frame->framebuffer = NULL;
    REQUIRE(!overlay_clock(frame, request, &fixture.client));
    REQUIRE(request->values[0] == 300000000);
    kfree(request);
    kfree(frame);
    return 0;
}

static int test_atomic_native(struct drm_device *device, void *data, struct drm_file *client)
{
    if (!mutex_trylock(&overlay_submit_lock)) return -EDEADLK;
    if (display.complete_previous)
    {
        display.complete_previous = false;
        dma_fence_signal(display.completion);
        overlay_reap();
    }
    mutex_unlock(&overlay_submit_lock);
    struct drm_mode_atomic *arg = data;
    struct overlay_request *request = kzalloc(sizeof(*request), GFP_KERNEL);
    if (!request) return -ENOMEM;
    int status = overlay_request_read(request, arg);
    uint64_t output = 0;
    uint32_t framebuffer = 0;
    bool has_plane = false;
    uint32_t offset = 0;
    ++fixture.calls;
    for (uint32_t object = 0; !status && object < request->arg.count_objs; ++object)
        for (uint32_t property = 0; property < request->counts[object]; ++property, ++offset)
        {
            if (request->objects[object] == 97 && request->properties[offset] == 12)
            {
                has_plane = true;
                framebuffer = request->values[offset];
            }
            if (request->objects[object] == 205 && request->properties[offset] == 13) output = request->values[offset];
        }
    if (!status && has_plane && (request->objects[0] != 69 || request->properties[0] != 11 || request->values[0] != 205)) status = -EPROTO;
    display.merged_framebuffer = framebuffer;
    if (has_plane && display.fail_merge && !(arg->flags & DRM_MODE_ATOMIC_TEST_ONLY)) status = -EINVAL;
    if (status || (arg->flags & DRM_MODE_ATOMIC_TEST_ONLY)) goto out;
    if (has_plane) display.current_framebuffer = framebuffer;
    if (output)
    {
        struct dma_fence *fence = test_create_fence(&display.crtc);
        if (!fence) { status = -ENOMEM; goto out; }
        struct sync_file *sync = sync_file_create(fence);
        if (!sync) { dma_fence_put(fence); status = -ENOMEM; goto out; }
        int descriptor = get_unused_fd_flags(O_CLOEXEC);
        if (descriptor < 0 || put_user(descriptor, (int __user *)output))
        {
            if (descriptor >= 0) put_unused_fd(descriptor);
            fput(sync->file);
            dma_fence_put(fence);
            status = -EFAULT;
            goto out;
        }
        fd_install(descriptor, sync->file);
        dma_fence_put(display.completion);
        display.completion = fence;
    }
out:
    kfree(request);
    return status;
}

static int test_atomic_request(struct overlay_request *request, unsigned long address, bool owner)
{
    request->fence = -1;
    request->arg.objs_ptr = address + offsetof(struct overlay_request, objects);
    request->arg.count_props_ptr = address + offsetof(struct overlay_request, counts);
    request->arg.props_ptr = address + offsetof(struct overlay_request, properties);
    request->arg.prop_values_ptr = address + offsetof(struct overlay_request, values);
    if (copy_to_user((void __user *)address, request, sizeof(*request))) return -EFAULT;
    struct pt_regs regs = {};
    regs.regs[0] = (uint64_t)&fixture.device;
    regs.regs[1] = (uint64_t)&request->arg;
    regs.regs[2] = (uint64_t)&fixture.client;
    static struct mm_struct foreign;
    struct mm_struct *registered = overlay_current.mm;
    if (!owner) WRITE_ONCE(overlay_current.mm, &foreign);
    int handled = overlay_atomic_hook(&regs);
    WRITE_ONCE(overlay_current.mm, registered);
    return handled ? (int)regs.regs[0] : -ENOSYS;
}

static struct dma_fence *test_take_fence(unsigned long address)
{
    int descriptor = -1;
    if (get_user(descriptor, (int __user *)(address + offsetof(struct overlay_request, fence))) || descriptor < 0) return NULL;
    struct dma_fence *fence = sync_file_get_fence(descriptor);
    close_fd(descriptor);
    return fence;
}

static int test_coordination(void)
{
    test_reset();
    REQUIRE(!start_drm_overlay(current, current->mm));
    display.connector.id = 69;
    display.connector.type = DRM_MODE_OBJECT_CONNECTOR;
    display.plane.base.id = 97;
    display.plane.base.type = DRM_MODE_OBJECT_PLANE;
    display.crtc.base.id = 205;
    display.crtc.base.type = DRM_MODE_OBJECT_CRTC;
    display.crtc.base.properties = &display.crtc_properties;
    display.crtc.state = &display.state;
    display.state.adjusted_mode.clock = 550000;
    drm_modeset_lock_init(&display.crtc.mutex);
    spin_lock_init(&display.crtc.fence_lock);
    const char *names[] = {"CRTC_ID", "FB_ID", "OUT_FENCE_PTR", "CRTC_ID", "IN_FENCE_FD", "ACTIVE", "core_clk"};
    for (uint32_t index = 0; index < ARRAY_SIZE(names); ++index)
    {
        display.properties[index].base.id = 11 + index;
        display.properties[index].base.type = DRM_MODE_OBJECT_PROPERTY;
        strscpy(display.properties[index].name, names[index], sizeof(display.properties[index].name));
    }
    for (uint32_t index = 0; index < ARRAY_SIZE(display.buffers); ++index) display.buffers[index].base.id = 100 + index;
    display.crtc_properties.count = 1;
    display.crtc_properties.properties[0] = &display.properties[6];
    overlay_current.create_fence = test_create_fence;
    overlay_current.find_object = test_find_object;
    overlay_current.find_framebuffer = test_find_framebuffer;
    overlay_current.get_plane = test_get_plane;
    overlay_current.get_property = test_get_property;
    overlay_current.atomic_ioctl = test_atomic_native;
    REQUIRE(!test_clock_budget());
    unsigned long address = vm_mmap(NULL, 0, PAGE_ALIGN(sizeof(struct overlay_request)) * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, 0);
    REQUIRE(!IS_ERR_VALUE(address));
    unsigned long carrier_address = address + PAGE_ALIGN(sizeof(struct overlay_request));
    struct overlay_request *request = kzalloc(sizeof(*request), GFP_KERNEL);
    struct overlay_request *carrier = kzalloc(sizeof(*carrier), GFP_KERNEL);
    REQUIRE(request && carrier);
    request->arg.flags = DRM_MODE_ATOMIC_NONBLOCK;
    REQUIRE(!overlay_request_set(request, 69, 11, 205, true));
    REQUIRE(!overlay_request_set(request, 97, 12, 100, true));
    REQUIRE(!overlay_request_set(request, 97, 14, 205, true));
    REQUIRE(!overlay_request_set(request, 97, 15, (uint64_t)-1, true));
    REQUIRE(!overlay_request_set(request, 205, 13, address + offsetof(struct overlay_request, fence), true));
    REQUIRE(!test_atomic_request(request, address, true));
    struct dma_fence *done = test_take_fence(address);
    REQUIRE(done && !dma_fence_get_status(done) && overlay_current.pending_count == 1 && !fixture.calls);
    carrier->arg.flags = DRM_MODE_ATOMIC_TEST_ONLY;
    REQUIRE(!overlay_request_set(carrier, 205, 13, carrier_address + offsetof(struct overlay_request, fence), true));
    REQUIRE(!test_atomic_request(carrier, carrier_address, false));
    REQUIRE(display.merged_framebuffer == 100 && !display.current_framebuffer && overlay_current.pending_count == 1 && !overlay_current.pending[0]->committed);
    carrier->arg.flags = DRM_MODE_ATOMIC_NONBLOCK;
    REQUIRE(!test_atomic_request(carrier, carrier_address, false));
    struct dma_fence *completed = test_take_fence(carrier_address);
    REQUIRE(completed && completed == display.completion && overlay_current.pending_count == 1 && overlay_current.pending[0]->committed);
    REQUIRE(!dma_fence_get_status(done));
    REQUIRE(!overlay_request_set(request, 97, 12, 101, true));
    REQUIRE(!test_atomic_request(request, address, true));
    struct dma_fence *next_done = test_take_fence(address);
    REQUIRE(next_done && overlay_current.pending_count == 2);
    REQUIRE(!test_atomic_request(carrier, carrier_address, false));
    struct dma_fence *next_completed = test_take_fence(carrier_address);
    REQUIRE(next_completed && display.merged_framebuffer == 101 && overlay_current.pending[1]->committed);
    REQUIRE(!dma_fence_get_status(done) && !dma_fence_get_status(next_done));
    REQUIRE(test_atomic_request(request, address, true) == -EBUSY);
    dma_fence_signal(completed);
    flush_work(&overlay_finish);
    mutex_lock(&overlay_submit_lock);
    bool active = overlay_current.active && overlay_current.active->framebuffer == &display.buffers[0];
    mutex_unlock(&overlay_submit_lock);
    REQUIRE(active && dma_fence_get_status(done) == 1);
    dma_fence_signal(next_completed);
    flush_work(&overlay_finish);
    mutex_lock(&overlay_submit_lock);
    active = overlay_current.active && overlay_current.active->framebuffer == &display.buffers[1] && !overlay_current.pending_count;
    mutex_unlock(&overlay_submit_lock);
    REQUIRE(active && dma_fence_get_status(next_done) == 1);
    dma_fence_put(next_completed);
    dma_fence_put(next_done);
    dma_fence_put(completed);
    dma_fence_put(done);
    REQUIRE(!overlay_request_set(request, 97, 12, 100, true));
    REQUIRE(!test_atomic_request(request, address, true));
    struct dma_fence *previous_done = test_take_fence(address);
    REQUIRE(previous_done);
    REQUIRE(!test_atomic_request(carrier, carrier_address, false));
    completed = test_take_fence(carrier_address);
    REQUIRE(completed && !dma_fence_get_status(previous_done));
    dma_fence_put(completed);
    REQUIRE(!overlay_request_set(request, 97, 12, 101, true));
    REQUIRE(!test_atomic_request(request, address, true));
    done = test_take_fence(address);
    REQUIRE(done);
    display.fail_merge = true;
    display.complete_previous = true;
    int calls = fixture.calls;
    REQUIRE(!test_atomic_request(carrier, carrier_address, false));
    completed = test_take_fence(carrier_address);
    REQUIRE(completed && fixture.calls == calls + 2);
    REQUIRE(dma_fence_get_status(done) == -EINVAL && !overlay_current.pending_count);
    REQUIRE(dma_fence_get_status(previous_done) == 1 && overlay_current.active->framebuffer == &display.buffers[0]);
    dma_fence_put(previous_done);
    dma_fence_signal(completed);
    dma_fence_put(completed);
    dma_fence_put(done);
    display.fail_merge = false;
    REQUIRE(!test_atomic_request(request, address, true));
    done = test_take_fence(address);
    REQUIRE(done && !dma_fence_get_status(done));
    REQUIRE(!test_atomic_request(carrier, carrier_address, false));
    completed = test_take_fence(carrier_address);
    REQUIRE(completed && !dma_fence_get_status(completed));
    REQUIRE(!stop_drm_overlay(NULL));
    REQUIRE(dma_fence_get_status(done) == -ECANCELED);
    dma_fence_signal(completed);
    flush_work(&overlay_finish);
    dma_fence_put(completed);
    dma_fence_put(done);
    dma_fence_put(display.completion);
    display.completion = NULL;
    drm_modeset_lock_fini(&display.crtc.mutex);
    vm_munmap(address, PAGE_ALIGN(sizeof(*request)) * 2);
    kfree(carrier);
    kfree(request);
    pr_info("DRM_OVERLAY_COORDINATION_PASS staged=1 test_only=1 merged=1 completed=1 failed=1 canceled=1 hardware=not_tested\n");
    return 0;
}

static int __init drm_gate_test_init(void)
{
    hooks = overlay_hooks;
    int status = test_start();
    if (!status) status = test_permissions();
    if (!status) status = test_coordination();
    stop_drm_overlay(NULL);
    if (!status) pr_info("DRM_OVERLAY_TEST_PASS cases=3 hardware=not_tested\n");
    return status;
}

static void __exit drm_gate_test_exit(void) {}
module_init(drm_gate_test_init);
module_exit(drm_gate_test_exit);
MODULE_LICENSE("GPL");