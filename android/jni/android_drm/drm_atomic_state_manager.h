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
    DrmDisplayPipeline &pipeline_;
    std::mutex commit_lock_;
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
    struct
    {
        std::mutex lock;
        bool submitted = false;
        std::shared_ptr<DrmFbIdHandle> active;
        uint64_t generation = 0;
        size_t head = 0;
        size_t count = 0;
        std::array<Staged, 4> frames;

        void Reset()
        {
            submitted = false;
            active.reset();
            for (auto &frame : frames) frame.Reset();
            head = count = 0;
            ++generation;
        }
    } pending_;

    int CommitFrame(uint32_t framebuffer, Io::Fd *completion, int acquire)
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
        request.flags = completion ? DRM_MODE_ATOMIC_NONBLOCK : 0;
        request.user_data = 0x4c5344524d434f31ULL;
        request.count_objs = completion ? objects.size() : 2;
        request.objs_ptr = reinterpret_cast<uint64_t>(objects.data());
        request.count_props_ptr = reinterpret_cast<uint64_t>(counts.data());
        request.props_ptr = reinterpret_cast<uint64_t>(properties.data());
        request.prop_values_ptr = reinterpret_cast<uint64_t>(values.data());
        status = (gDrmAtomicTestCommit ? gDrmAtomicTestCommit(pipeline_.GetFd(), &request) : ioctl(pipeline_.GetFd(), DRM_IOCTL_MODE_ATOMIC, &request)) < 0 ? -errno : 0;
        Io::Fd returnedFence{fence};
        if (status && status != -EBUSY && status != -EAGAIN)
        {
            // 保存实际提交值，区分属性校验失败与提交后的 fence 错误。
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
        pending_.submitted = true;
        ++pending_.count;
        if (next.completion.get() < 0) return -EPROTO;
        return status;
    }

    int Complete(int timeout, uint32_t &framebuffer, int64_t &elapsedUs)
    {
        int status = 0;
        framebuffer = 0;
        bool completed = false;
        std::unique_lock lock{pending_.lock, std::defer_lock};
        if (timeout == 0)
        {
            if (!lock.try_lock()) return -EINPROGRESS;
        }
        else lock.lock();
        if (!pending_.count) return -ENODATA;
        if (timeout)
        {
            const uint64_t generation = pending_.generation;
            Io::Fd waiting{fcntl(pending_.frames[pending_.head].completion.get(), F_DUPFD_CLOEXEC, 0)};
            if (waiting.get() < 0) return -errno;
            lock.unlock();
            status = Io::FenceStatus(waiting, timeout, completed);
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
        // 失败帧已结束也要出队，但不能替换仍在扫描的上一张成功帧。
        if (!status) pending_.active = std::move(staged.framebuffer);
        staged.Reset();
        pending_.head = (pending_.head + 1) % pending_.frames.size();
        --pending_.count;
        ++pending_.generation;
        return status;
    }

    int Detach()
    {
        int status = 0;
        std::lock_guard commitLock{commit_lock_};
        std::lock_guard lock{pending_.lock};
        if (!pending_.submitted) return status;
        status = CommitFrame(0, nullptr, -1);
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