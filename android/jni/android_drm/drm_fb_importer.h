#pragma once

#include "drm_device.h"
#include <drm/drm_fourcc.h>
#include <map>

struct DrmBufferInfo
{
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t pitch = 0;
    uint64_t offset = 0;
    uint64_t size = 0;

    bool operator==(const DrmBufferInfo &) const = default;
    bool IsValid() const
    {
        return width && height && width <= 16384 && height <= 16384 && pitch >= uint64_t(width) * 4 && pitch <= UINT32_MAX && offset <= UINT32_MAX && size >= offset && size - offset >= pitch * height;
    }
};

struct DrmFbIdHandle
{
    std::shared_ptr<const Io::Fd> descriptor;
    Io::Fd dmaBuffer;
    uint32_t handle = 0;
    uint32_t id = 0;
    DrmBufferInfo info;

    DrmFbIdHandle() = default;
    DrmFbIdHandle(const DrmFbIdHandle &) = delete;
    DrmFbIdHandle &operator=(const DrmFbIdHandle &) = delete;
    ~DrmFbIdHandle()
    {
        if (!descriptor) return;
        if (id) DrmCall(descriptor->get(), DRM_IOCTL_MODE_RMFB, &id);
        if (handle)
        {
            drm_gem_close released{};
            released.handle = handle;
            DrmCall(descriptor->get(), DRM_IOCTL_GEM_CLOSE, &released);
        }
    }
};

class DrmFbImporter
{
    DrmDevice &device_;
    std::shared_ptr<const Io::Fd> descriptor_;
    std::map<uint32_t, std::weak_ptr<DrmFbIdHandle>> cache_;

public:
    explicit DrmFbImporter(DrmDevice &device) : device_(device)
    {
    }

    int GetOrCreateFbId(int source, const DrmBufferInfo &info, std::shared_ptr<DrmFbIdHandle> &result)
    {
        if (device_.GetFd() < 0 || source < 0 || !info.IsValid()) return -EINVAL;
        if (result) return -EALREADY;
        if (descriptor_ != device_.ShareFd())
        {
            Reset();
            descriptor_ = device_.ShareFd();
        }
        auto created = std::make_shared<DrmFbIdHandle>();
        created->descriptor = descriptor_;
        created->info = info;
        created->dmaBuffer.reset(fcntl(source, F_DUPFD_CLOEXEC, 0));
        if (created->dmaBuffer.get() < 0) return -errno;
        drm_prime_handle prime{};
        prime.fd = created->dmaBuffer.get();
        int status = DrmCall(descriptor_->get(), DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime);
        if (status) return status;
        const auto found = cache_.find(prime.handle);
        if (found != cache_.end())
            if (auto existing = found->second.lock())
            {
                if (existing->info != info) return -EINVAL;
                result = std::move(existing);
                return 0;
            }
        created->handle = prime.handle;
        drm_mode_fb_cmd2 registered{};
        registered.width = info.width;
        registered.height = info.height;
        registered.pixel_format = DRM_FORMAT_ARGB8888;
        registered.handles[0] = prime.handle;
        registered.pitches[0] = static_cast<uint32_t>(info.pitch);
        registered.offsets[0] = static_cast<uint32_t>(info.offset);
        status = DrmCall(descriptor_->get(), DRM_IOCTL_MODE_ADDFB2, &registered);
        if (status) return status;
        created->id = registered.fb_id;
        for (auto entry = cache_.begin(); entry != cache_.end();)
            if (entry->second.expired()) entry = cache_.erase(entry);
            else ++entry;
        cache_[prime.handle] = created;
        result = std::move(created);
        return 0;
    }

    void Reset()
    {
        cache_.clear();
        descriptor_.reset();
    }
};