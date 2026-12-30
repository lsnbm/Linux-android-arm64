#pragma once

#include "drm_display_pipeline.h"
#include "drm_fb_importer.h"
#include "drm_sync_fence.h"
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <mutex>

inline int (*gDrmAtomicTestCommit)(int descriptor, drm_mode_atomic *request) = nullptr;

class DrmAtomicStateManager
{
    struct Staged
    {
        std::shared_ptr<DrmFbIdHandle> framebuffer;
        Io::Fd completion;
        std::chrono::steady_clock::time_point started;

        void Reset()
        {
            framebuffer.reset();
            completion.reset();
            started = {};
        }
    };

    DrmDisplayPipeline &pipeline_;
    std::mutex commit_lock_;
    struct
    {
        std::mutex lock;
        size_t count = 0;
        size_t head = 0;
        std::array<Staged, 4> frames;
        uint64_t generation = 0;
        bool submitted = false;
        std::shared_ptr<DrmFbIdHandle> active;

        void Reset()
        {
            submitted = false;
            active.reset();
            for (auto &frame : frames) frame.Reset();
            head = count = 0;
            ++generation;
        }
    } pending_;

    // 提交或撤层时判断 plane 当前帧是否仍属于本会话（调用方持有 pending_.lock）。
    bool PlaneOwnedLocked(uint32_t framebufferId, uint32_t crtcId) const
    {
        if (crtcId != pipeline_.crtc.crtc_id) return false;
        if (pending_.active && framebufferId == pending_.active->id) return true;
        for (const auto &frame : pending_.frames)
            if (frame.framebuffer && framebufferId == frame.framebuffer->id) return true;
        return false;
    }

    int CommitFrame(uint32_t framebuffer, Io::Fd *completion, int acquire, bool testOnly = false)
    {
        int status = 0;
        const auto &plane = pipeline_.plane;
        if (!pipeline_.connector || !pipeline_.connector_crtc_property || !plane.info.plane_id || plane.identifiers.size() < 11) return -ENODEV;
        if (plane.identifiers.size() > 30 || plane.values.size() != plane.identifiers.size()) return -EOVERFLOW;
        if (completion && completion->get() >= 0) return -EBUSY;
        if (completion && !pipeline_.out_fence_property) return -EOPNOTSUPP;
        std::array<uint32_t, 32> properties{};
        std::array<uint64_t, 32> values{};
        const uint32_t planeCount = framebuffer ? static_cast<uint32_t>(plane.identifiers.size()) : 2;
        properties[0] = pipeline_.connector_crtc_property;
        values[0] = pipeline_.crtc.crtc_id;
        std::copy_n(plane.identifiers.begin(), planeCount, properties.begin() + 1);
        std::copy_n(plane.values.begin(), planeCount, values.begin() + 1);
        values[1] = framebuffer;
        values[2] = framebuffer ? pipeline_.crtc.crtc_id : 0;
        values[3] = static_cast<uint64_t>(static_cast<int64_t>(acquire));
        const std::array<uint32_t, 3> objects{pipeline_.connector, plane.info.plane_id, pipeline_.crtc.crtc_id};
        const std::array<uint32_t, 3> counts{1, planeCount, 1};
        int fence = -1;
        if (completion)
        {
            properties[planeCount + 1] = pipeline_.out_fence_property;
            values[planeCount + 1] = reinterpret_cast<uint64_t>(&fence);
        }
        drm_mode_atomic request{};
        request.flags = testOnly ? DRM_MODE_ATOMIC_TEST_ONLY : completion ? DRM_MODE_ATOMIC_NONBLOCK : 0;
        request.user_data = 0x4c5344524d434f31ULL;
        request.count_objs = completion ? objects.size() : 2;
        request.objs_ptr = reinterpret_cast<uint64_t>(objects.data());
        request.count_props_ptr = reinterpret_cast<uint64_t>(counts.data());
        request.props_ptr = reinterpret_cast<uint64_t>(properties.data());
        request.prop_values_ptr = reinterpret_cast<uint64_t>(values.data());
        // 与 DrmCall 一致：GKI 在提交生效前被信号中断时允许重新提交同一请求。
        do
        {
            status = gDrmAtomicTestCommit ? gDrmAtomicTestCommit(pipeline_.GetFd(), &request) : ioctl(pipeline_.GetFd(), DRM_IOCTL_MODE_ATOMIC, &request);
        } while (status < 0 && errno == EINTR);
        status = status < 0 ? -errno : 0;
        Io::Fd returnedFence{fence};
        if (status && status != -EBUSY && status != -EAGAIN)
        {
            std::fprintf(stderr, "DRM_ATOMIC_FAILURE stage=ioctl domain=errno status=%d flags=0x%x fb=%u connector=%u plane=%u crtc=%u mode_width=%u mode_height=%u\n", status, request.flags, framebuffer, pipeline_.connector, plane.info.plane_id, pipeline_.crtc.crtc_id, pipeline_.crtc.mode.hdisplay, pipeline_.crtc.mode.vdisplay);
            for (uint32_t index = 0; index < planeCount; ++index)
            {
                const char *name = "unknown";
                for (const auto &property : plane.properties.entries)
                    if (property.info.prop_id == properties[index + 1])
                    {
                        name = property.info.name;
                        break;
                    }
                std::fprintf(stderr, "DRM_ATOMIC_PROPERTY object=%u id=%u name=%.*s value=%llu\n", plane.info.plane_id, properties[index + 1], DRM_PROP_NAME_LEN, name, static_cast<unsigned long long>(values[index + 1]));
            }
        }
        if (status) return status;
        if (completion) completion->reset(returnedFence.release());
        return status;
    }

public:
    explicit DrmAtomicStateManager(DrmDisplayPipeline &pipeline) : pipeline_(pipeline)
    {
    }

    int Test(uint32_t framebuffer)
    {
        if (!framebuffer) return -EINVAL;
        std::lock_guard commitLock{commit_lock_};
        return CommitFrame(framebuffer, nullptr, -1, true);
    }

    int ExecuteAtomicCommit(const std::shared_ptr<DrmFbIdHandle> &framebuffer, int acquire = -1)
    {
        int status = 0;
        std::lock_guard commitLock{commit_lock_};
        std::unique_lock lock{pending_.lock};
        if (!framebuffer || !framebuffer->id || acquire < -1) return -EINVAL;
        if (pending_.active == framebuffer || pending_.count == pending_.frames.size()) return -EBUSY;
        for (const auto &pending : pending_.frames)
            if (pending.framebuffer == framebuffer) return -EBUSY;
        const auto started = std::chrono::steady_clock::now();
        Io::Fd completion;
        lock.unlock();
        status = CommitFrame(framebuffer->id, &completion, acquire);
        if (status) return status;
        lock.lock();
        auto &next = pending_.frames[(pending_.head + pending_.count) % pending_.frames.size()];
        next.framebuffer = framebuffer;
        next.started = started;
        next.completion.reset(completion.release());
        if (next.completion.get() < 0)
        {
            // 提交成功却没拿到输出 fence，回滚入队状态，避免僵尸帧污染完成队列。
            next.Reset();
            std::fprintf(stderr, "DRM_COMMIT_FENCE_MISSING fb=%u\n", framebuffer->id);
            return -EPROTO;
        }
        pending_.submitted = true;
        ++pending_.count;
        return status;
    }

    int Complete(int timeout, uint32_t &framebuffer, int64_t &elapsedUs)
    {
        int status = 0;
        framebuffer = 0;
        bool completed = false;
        // pending_.lock 只保护短暂的队列读写；普通 lock 避免与提交线程撞锁时
        // 误判 -EINPROGRESS 而跳过完成事件。
        std::unique_lock lock{pending_.lock};
        if (!pending_.count) return -ENODATA;
        if (timeout)
        {
            const uint64_t generation = pending_.generation;
            Io::Fd waiting{fcntl(pending_.frames[pending_.head].completion.get(), F_DUPFD_CLOEXEC, 0)};
            if (waiting.get() < 0) return -errno;
            lock.unlock();
            status = Io::FenceStatus(waiting, timeout, completed);
            if (status == -EINPROGRESS && timeout >= 1000)
            {
                sync_file_info info{};
                if (ioctl(waiting.get(), SYNC_IOC_FILE_INFO, &info) == 0)
                {
                    std::fprintf(stderr, "DRM_FENCE_TIMEOUT name=%.*s status=%d fences=%u\n", static_cast<int>(sizeof(info.name)), info.name, info.status, info.num_fences);
                    if (info.num_fences && info.num_fences <= 32)
                    {
                        std::array<sync_fence_info, 32> fences{};
                        info.sync_fence_info = reinterpret_cast<uint64_t>(fences.data());
                        if (ioctl(waiting.get(), SYNC_IOC_FILE_INFO, &info) == 0)
                            for (uint32_t index = 0; index < info.num_fences && index < fences.size(); ++index)
                                std::fprintf(stderr, "DRM_FENCE_PENDING driver=%.*s object=%.*s status=%d timestamp=%llu\n", static_cast<int>(sizeof(fences[index].driver_name)), fences[index].driver_name, static_cast<int>(sizeof(fences[index].obj_name)), fences[index].obj_name, fences[index].status, static_cast<unsigned long long>(fences[index].timestamp_ns));
                    }
                }
                lock.lock();
                for (size_t offset = 0; offset < pending_.count; ++offset)
                {
                    const auto &frame = pending_.frames[(pending_.head + offset) % pending_.frames.size()];
                    sync_file_info queued{};
                    const int queried = ioctl(frame.completion.get(), SYNC_IOC_FILE_INFO, &queued);
                    std::fprintf(stderr, "DRM_FENCE_QUEUE index=%zu fb=%u query=%d status=%d name=%.*s\n", offset, frame.framebuffer->id, queried < 0 ? -errno : 0, queued.status, static_cast<int>(sizeof(queued.name)), queued.name);
                }
                lock.unlock();
            }
            if (!completed) return status;
            lock.lock();
            if (generation != pending_.generation || !pending_.count) return -ECANCELED;
        }
        else
        {
            status = Io::FenceStatus(pending_.frames[pending_.head].completion, 0, completed);
            if (!completed) return status;
        }
        auto &staged = pending_.frames[pending_.head];
        framebuffer = staged.framebuffer->id;
        elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - staged.started).count();
        if (status) std::fprintf(stderr, "DRM_ATOMIC_FAILURE stage=completion_fence domain=errno status=%d fb=%u elapsed_us=%lld\n", status, framebuffer, static_cast<long long>(elapsedUs));
        // 失败帧已结束也要出队，但不替换仍在扫描的上一张成功帧。
        if (!status) pending_.active = std::move(staged.framebuffer);
        staged.Reset();
        pending_.head = (pending_.head + 1) % pending_.frames.size();
        --pending_.count;
        ++pending_.generation;
        return status;
    }

    // 当前 plane 是否仍由本会话的 framebuffer 占据；用于判断配置失效后
    // 能否只排空在途帧并继续复用扫描资源，而不必撤层重建。
    bool IsOwned()
    {
        std::lock_guard commitLock{commit_lock_};
        std::lock_guard lock{pending_.lock};
        if (!pending_.submitted || !pending_.active) return false;
        drm_mode_get_plane current{};
        current.plane_id = pipeline_.plane.info.plane_id;
        if (DrmCall(pipeline_.GetFd(), DRM_IOCTL_MODE_GETPLANE, &current)) return false;
        return PlaneOwnedLocked(current.fb_id, current.crtc_id);
    }

    int Detach()
    {
        int status = 0;
        std::lock_guard commitLock{commit_lock_};
        std::lock_guard lock{pending_.lock};
        if (!pending_.submitted) return status;
        drm_mode_get_plane current{};
        current.plane_id = pipeline_.plane.info.plane_id;
        status = DrmCall(pipeline_.GetFd(), DRM_IOCTL_MODE_GETPLANE, &current);
        if (status) return status;
        // 系统已接管或关闭的 plane 不再属于本会话，不能撤掉它的新 framebuffer。
        if (!PlaneOwnedLocked(current.fb_id, current.crtc_id))
        {
            pending_.Reset();
            return status;
        }
        status = CommitFrame(0, nullptr, -1);
        if (status == -ESTALE)
        {
            // 内核按当前 plane 实际 fb 判定后可返回 ESTALE 表示已被系统接管；
            // 必须再查一次 plane，仍显示本会话帧时不能当作已撤层释放扫描内存。
            drm_mode_get_plane current{};
            current.plane_id = pipeline_.plane.info.plane_id;
            const int queried = DrmCall(pipeline_.GetFd(), DRM_IOCTL_MODE_GETPLANE, &current);
            if (queried) return queried;
            if (PlaneOwnedLocked(current.fb_id, current.crtc_id)) return -EBUSY;
            status = 0;
        }
        if (status) return status;
        pending_.Reset();
        return status;
    }

    void Reset()
    {
        std::lock_guard commitLock{commit_lock_};
        std::lock_guard lock{pending_.lock};
        pending_.Reset();
    }
};
