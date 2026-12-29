#pragma once

#include "drm_display_pipeline.h"
#include "drm_fb_importer.h"
#include "include/base/sync_fence.h"
#include <chrono>
#include <mutex>

class DrmAtomicStateManager
{
    DrmDisplayPipeline &pipeline_;
    std::mutex lock_;
    bool submitted_ = false;
    std::shared_ptr<DrmFbIdHandle> active_;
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
    size_t pending_head_ = 0;
    size_t pending_count_ = 0;
    std::array<Staged, 4> pending_;

    int CommitFrame(uint32_t framebuffer, Io::Fd *completion, int acquire)
    {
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
        request.count_objs = completion ? objects.size() : 2;
        request.objs_ptr = reinterpret_cast<uint64_t>(objects.data());
        request.count_props_ptr = reinterpret_cast<uint64_t>(counts.data());
        request.props_ptr = reinterpret_cast<uint64_t>(properties.data());
        request.prop_values_ptr = reinterpret_cast<uint64_t>(values.data());
        const int result = ioctl(pipeline_.GetFd(), DRM_IOCTL_MODE_ATOMIC, &request);
        const int status = result < 0 ? -errno : 0;
        Io::Fd returnedFence{fence};
        if (!status && completion) completion->reset(returnedFence.release());
        return status;
    }

public:
    explicit DrmAtomicStateManager(DrmDisplayPipeline &pipeline) : pipeline_(pipeline)
    {
    }

    int ExecuteAtomicCommit(const std::shared_ptr<DrmFbIdHandle> &framebuffer, int acquire = -1)
    {
        std::lock_guard lock{lock_};
        if (!framebuffer || !framebuffer->id || acquire < -1) return -EINVAL;
        if (active_ == framebuffer || pending_count_ == pending_.size()) return -EBUSY;
        for (const auto &pending : pending_)
            if (pending.framebuffer == framebuffer) return -EBUSY;
        auto &next = pending_[(pending_head_ + pending_count_) % pending_.size()];
        next.framebuffer = framebuffer;
        next.started = std::chrono::steady_clock::now();
        const int status = CommitFrame(framebuffer->id, &next.completion, acquire);
        if (status)
        {
            next.Reset();
            return status;
        }
        submitted_ = true;
        ++pending_count_;
        return next.completion.get() < 0 ? -EPROTO : 0;
    }

    int Complete(int timeout, uint32_t &framebuffer, int64_t &elapsedUs)
    {
        std::unique_lock lock{lock_, std::defer_lock};
        if (timeout == 0)
        {
            // Atomic commit holds this mutex across ioctl; zero-timeout polling must not wait for it.
            if (!lock.try_lock()) return -EINPROGRESS;
        }
        else lock.lock();
        if (!pending_count_) return -ENODATA;
        auto &staged = pending_[pending_head_];
        const int status = Io::FenceStatus(staged.completion, timeout);
        if (status) return status;
        framebuffer = staged.framebuffer->id;
        elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - staged.started).count();
        active_ = std::move(staged.framebuffer);
        staged.Reset();
        pending_head_ = (pending_head_ + 1) % pending_.size();
        --pending_count_;
        return 0;
    }

    int Detach()
    {
        std::lock_guard lock{lock_};
        if (!submitted_) return 0;
        const int status = CommitFrame(0, nullptr, -1);
        if (!status)
        {
            submitted_ = false;
            active_.reset();
            for (auto &pending : pending_) pending.Reset();
            pending_head_ = pending_count_ = 0;
        }
        return status;
    }

    void Reset()
    {
        std::lock_guard lock{lock_};
        submitted_ = false;
        active_.reset();
        for (auto &pending : pending_) pending.Reset();
        pending_head_ = pending_count_ = 0;
    }
};