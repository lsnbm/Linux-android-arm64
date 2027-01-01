#include "android_drm/drm_atomic_state_manager.h"
#include <cstdarg>
#include <cstdio>

static struct
{
    int commit_error = 0;
    int interruptions = 0;
    int commit_calls = 0;
    uint32_t commit_objects = 0;
    int ready = 1;
    int query_error = 0;
    int fence_status = 1;
    uint32_t plane_framebuffer = 0;
    int plane_query_error = 0;
    bool missing_fence = false;
} fixture;

extern "C" int __wrap_poll(pollfd *events, nfds_t count, int timeout)
{
    if (count != 1 || events[0].fd < 0)
    {
        errno = EINVAL;
        return -1;
    }
    events[0].revents = fixture.fence_status < 0 ? POLLERR : POLLIN;
    return fixture.ready;
}

extern "C" int __wrap_ioctl(int descriptor, unsigned long request, ...)
{
    if (request == DRM_IOCTL_MODE_GETPLANE)
    {
        if (fixture.plane_query_error)
        {
            errno = fixture.plane_query_error;
            return -1;
        }
        va_list arguments;
        va_start(arguments, request);
        auto *plane = va_arg(arguments, drm_mode_get_plane *);
        va_end(arguments);
        plane->crtc_id = 205;
        plane->fb_id = fixture.plane_framebuffer;
        return 0;
    }
    if (descriptor < 0 || request != SYNC_IOC_FILE_INFO || fixture.query_error)
    {
        errno = fixture.query_error ? fixture.query_error : EINVAL;
        return -1;
    }
    va_list arguments;
    va_start(arguments, request);
    auto *info = va_arg(arguments, sync_file_info *);
    va_end(arguments);
    info->status = fixture.fence_status;
    return 0;
}

static int TestCommit(int descriptor, drm_mode_atomic *request)
{
    int status = 0;
    ++fixture.commit_calls;
    fixture.commit_objects = request->count_objs;
    if (fixture.interruptions)
    {
        --fixture.interruptions;
        errno = EINTR;
        return -1;
    }
    if (fixture.commit_error)
    {
        errno = fixture.commit_error;
        return -1;
    }
    auto *values = reinterpret_cast<uint64_t *>(request->prop_values_ptr);
    if (request->flags & DRM_MODE_ATOMIC_TEST_ONLY) return status;
    const bool planeFirst = (request->flags & DRM_MODE_ATOMIC_NONBLOCK) && request->count_objs == 2;
    fixture.plane_framebuffer = static_cast<uint32_t>(values[planeFirst ? 0 : 1]);
    if (!(request->flags & DRM_MODE_ATOMIC_NONBLOCK) || fixture.missing_fence) return status;
    const auto *counts = reinterpret_cast<const uint32_t *>(request->count_props_ptr);
    uint32_t fenceIndex = 0;
    for (uint32_t object = 0; object + 1 < request->count_objs; ++object) fenceIndex += counts[object];
    auto *output = reinterpret_cast<int *>(values[fenceIndex]);
    *output = open("/dev/null", O_RDONLY | O_CLOEXEC);
    if (*output < 0) return -1;
    return status;
}

#define CHECK(condition) \
    do \
    { \
        if (!(condition)) \
        { \
            std::printf("DRM_COMPLETION_FAIL line=%d condition=%s\n", __LINE__, #condition); \
            return 1; \
        } \
    } while (0)

static int TestCompletion(int timeout, int failure, size_t depth)
{
    int status = 0;
    DrmDevice device;
    DrmDisplayPipeline pipeline{device};
    pipeline.connector = 69;
    pipeline.connector_crtc_property = 11;
    pipeline.out_fence_property = 13;
    pipeline.crtc.crtc_id = 205;
    pipeline.plane.info.plane_id = 132;
    pipeline.plane.identifiers.resize(11);
    pipeline.plane.values.resize(11);
    pipeline.max_pending = depth;
    DrmAtomicStateManager atomic{pipeline};
    auto active = std::make_shared<DrmFbIdHandle>();
    auto failed = std::make_shared<DrmFbIdHandle>();
    auto next = std::make_shared<DrmFbIdHandle>();
    active->id = 100;
    failed->id = 101;
    next->id = 102;
    std::weak_ptr<DrmFbIdHandle> active_reference = active;
    std::weak_ptr<DrmFbIdHandle> failed_reference = failed;
    std::weak_ptr<DrmFbIdHandle> next_reference = next;
    uint32_t framebuffer = 0;
    int64_t elapsed = 0;
    fixture = {};
    // ioctl 拒绝的帧不能入队，同一 framebuffer 随后仍可正常提交。
    fixture.commit_error = EINVAL;
    CHECK(atomic.ExecuteAtomicCommit(active) == -EINVAL);
    CHECK(fixture.commit_calls == 1);
    CHECK(atomic.Complete(timeout, framebuffer, elapsed) == -ENODATA);
    CHECK(!atomic.Detach());
    fixture.commit_error = 0;
    fixture.interruptions = 2;
    CHECK(!atomic.ExecuteAtomicCommit(active) && atomic.InFlight() && atomic.Uses(active));
    CHECK(fixture.commit_objects == 3);
    CHECK(fixture.commit_calls == 4 && !fixture.interruptions);
    CHECK(!atomic.Complete(timeout, framebuffer, elapsed) && framebuffer == 100);
    CHECK(!atomic.InFlight() && atomic.Uses(active));
    CHECK(!atomic.ExecuteAtomicCommit(failed));
    CHECK(fixture.commit_objects == 2);
    CHECK(atomic.ExecuteAtomicCommit(next) == (depth == 1 ? -EBUSY : 0));
    CHECK(atomic.Uses(next) == (depth == 2) && !atomic.CanSubmit());
    CHECK(atomic.ExecuteAtomicCommit(next) == -EBUSY);
    active.reset();
    failed.reset();
    framebuffer = 0;

    // 超时、查询失败和未完成状态均须保留队首及其 framebuffer 引用。
    fixture.ready = 0;
    CHECK(atomic.Complete(timeout, framebuffer, elapsed) == -EINPROGRESS && !framebuffer);
    CHECK(!failed_reference.expired());
    fixture.ready = 1;
    fixture.query_error = EIO;
    CHECK(atomic.Complete(timeout, framebuffer, elapsed) == -EIO && !framebuffer);
    CHECK(!failed_reference.expired());
    fixture.query_error = 0;
    fixture.fence_status = 0;
    CHECK(atomic.Complete(timeout, framebuffer, elapsed) == -EINPROGRESS && !framebuffer);
    CHECK(!failed_reference.expired());

    // 失败完成只消费一次，保留原显示帧，并允许后续成功帧继续推进。
    fixture.fence_status = failure;
    CHECK(atomic.Complete(timeout, framebuffer, elapsed) == failure && framebuffer == 101);
    CHECK(failed_reference.expired() && !active_reference.expired());
    CHECK(atomic.InFlight() == (depth == 2));
    if (depth == 1) CHECK(!atomic.ExecuteAtomicCommit(next));
    next.reset();
    fixture.fence_status = 1;
    CHECK(!atomic.Complete(timeout, framebuffer, elapsed) && framebuffer == 102);
    CHECK(active_reference.expired() && !next_reference.expired());
    CHECK(!atomic.InFlight());
    CHECK(atomic.Complete(timeout, framebuffer, elapsed) == -ENODATA && !framebuffer);
    const int before_detach = fixture.commit_calls;
    fixture.interruptions = 1;
    CHECK(!atomic.Detach());
    CHECK(fixture.commit_calls == before_detach + 2 && !fixture.interruptions);
    CHECK(next_reference.expired());
    auto missing = std::make_shared<DrmFbIdHandle>();
    missing->id = 103;
    std::weak_ptr<DrmFbIdHandle> missing_reference = missing;
    fixture.missing_fence = true;
    CHECK(atomic.ExecuteAtomicCommit(missing) == -EPROTO && atomic.InFlight());
    missing.reset();
    CHECK(!missing_reference.expired());
    CHECK(atomic.Complete(timeout, framebuffer, elapsed) == -EPROTO && !framebuffer);
    CHECK(!atomic.Detach() && missing_reference.expired());
    return status;
}

int main()
{
    int status = 0;
    gDrmAtomicTestCommit = TestCommit;
    for (int released : {0, 1})
    {
        fixture = {};
        DrmDevice device;
        DrmDisplayPipeline pipeline{device};
        pipeline.connector = 69;
        pipeline.connector_crtc_property = 11;
        pipeline.out_fence_property = 13;
        pipeline.crtc.crtc_id = 205;
        pipeline.plane.info.plane_id = 132;
        pipeline.plane.identifiers.resize(11);
        pipeline.plane.values.resize(11);
        DrmAtomicStateManager atomic{pipeline};
        auto framebuffer = std::make_shared<DrmFbIdHandle>();
        framebuffer->id = 100;
        CHECK(!atomic.Test(framebuffer->id) && !fixture.plane_framebuffer);
        uint32_t completed = 0;
        int64_t elapsed = 0;
        CHECK(atomic.Complete(0, completed, elapsed) == -ENODATA);
        CHECK(!atomic.ExecuteAtomicCommit(framebuffer));
        CHECK(!atomic.Complete(0, completed, elapsed));
        const int beforeDetach = fixture.commit_calls;
        fixture.plane_query_error = EIO;
        CHECK(atomic.Detach() == -EIO && fixture.commit_calls == beforeDetach);
        fixture.plane_query_error = 0;
        fixture.plane_framebuffer = released ? 999 : 0;
        CHECK(!atomic.Detach() && fixture.commit_calls == beforeDetach);
        CHECK(fixture.plane_framebuffer == static_cast<uint32_t>(released ? 999 : 0));
    }
    std::puts("DRM_PLANE_OWNERSHIP_PASS cases=2 hardware=not_tested");
    for (int scalerVersion : {0, 1, 2})
    {
        fixture = {};
        DrmDevice device;
        DrmDisplayPipeline pipeline{device};
        pipeline.connector = 69;
        pipeline.connector_crtc_property = 101;
        pipeline.out_fence_property = 102;
        pipeline.crtc.crtc_id = 205;
        pipeline.crtc.mode.hdisplay = 1904;
        pipeline.crtc.mode.vdisplay = 3040;
        pipeline.plane.info.plane_id = 97;
        for (const char *name : {"FB_ID", "CRTC_ID", "IN_FENCE_FD", "SRC_X", "SRC_Y", "SRC_W", "SRC_H", "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"})
        {
            auto &property = pipeline.plane.properties.entries.emplace_back();
            property.info.prop_id = static_cast<uint32_t>(pipeline.plane.properties.entries.size());
            std::snprintf(property.info.name, sizeof(property.info.name), "%s", name);
        }
        if (scalerVersion)
            for (const char *name : {scalerVersion == 1 ? "scaler_v1" : "scaler_v2", "h_decimate", "v_decimate", "src_config"})
            {
                auto &property = pipeline.plane.properties.entries.emplace_back();
                property.info.prop_id = static_cast<uint32_t>(pipeline.plane.properties.entries.size());
                property.value = 123;
                std::snprintf(property.info.name, sizeof(property.info.name), "%s", name);
            }
        CHECK(!pipeline.plane.Configure(-1, pipeline.crtc.crtc_id, pipeline.crtc.mode.hdisplay, pipeline.crtc.mode.vdisplay));
        CHECK(pipeline.plane.identifiers.size() == static_cast<size_t>(scalerVersion ? 15 : 11));
        CHECK(pipeline.plane.values[5] == uint64_t{1904} << 16 && pipeline.plane.values[6] == uint64_t{3040} << 16);
        CHECK(pipeline.plane.values[9] == 1904 && pipeline.plane.values[10] == 3040);
        for (size_t index = 11; index < pipeline.plane.values.size(); ++index) CHECK(!pipeline.plane.values[index]);
        DrmAtomicStateManager atomic{pipeline};
        auto framebuffer = std::make_shared<DrmFbIdHandle>();
        framebuffer->id = 100;
        uint32_t completed = 0;
        int64_t elapsed = 0;
        CHECK(!atomic.ExecuteAtomicCommit(framebuffer));
        CHECK(!atomic.Complete(0, completed, elapsed) && completed == framebuffer->id);
        CHECK(!atomic.Detach());
    }
    std::puts("DRM_PLANE_CONFIG_PASS cases=3 hardware=not_tested");
    for (int timeout : {0, 20})
        for (int failure : {-ESTALE, -ECANCELED, -EIO})
            for (size_t depth : {size_t{1}, size_t{2}})
        {
            status = TestCompletion(timeout, failure, depth);
            if (status) return status;
        }
    gDrmAtomicTestCommit = nullptr;
    std::puts("DRM_COMPLETION_PASS cases=12 hardware=not_tested");
    return status;
}