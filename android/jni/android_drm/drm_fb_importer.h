#pragma once

#include "drm_device.h"
#include <drm/drm_fourcc.h>
#include <cstdio>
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
    bool dumb = false;
    DrmBufferInfo info;

    DrmFbIdHandle() = default;
    DrmFbIdHandle(const DrmFbIdHandle &) = delete;
    DrmFbIdHandle &operator=(const DrmFbIdHandle &) = delete;
    ~DrmFbIdHandle()
    {
        if (!descriptor) return;
        if (id) DrmCall(descriptor->get(), DRM_IOCTL_MODE_RMFB, &id);
        if (!handle) return;
        // 自建 dumb buffer 与 PRIME 导入的 GEM handle 使用各自配对的释放接口。
        if (dumb)
        {
            drm_mode_destroy_dumb released{};
            released.handle = handle;
            DrmCall(descriptor->get(), DRM_IOCTL_MODE_DESTROY_DUMB, &released);
        }
        else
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

    // DRM 持有扫描资源；Vulkan 另行导入 dma-buf 副本，pitch/size 以驱动返回值为准。
    int CreateDumb(uint32_t width, uint32_t height, std::shared_ptr<DrmFbIdHandle> &result)
    {
        int status = 0;
        if (device_.GetFd() < 0) return -ENODEV;
        if (!width || !height || width > 16384 || height > 16384) return -EINVAL;
        if (result) return -EALREADY;
        auto created = std::make_shared<DrmFbIdHandle>();
        created->descriptor = device_.ShareFd();
        drm_mode_create_dumb allocation{};
        allocation.width = width;
        allocation.height = height;
        allocation.bpp = 32;
        status = DrmCall(device_.GetFd(), DRM_IOCTL_MODE_CREATE_DUMB, &allocation);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=drm_create_dumb domain=errno status=%d width=%u height=%u\n", status, width, height);
            return status;
        }
        created->handle = allocation.handle;
        created->dumb = true;
        created->info = {width, height, allocation.pitch, 0, allocation.size};
        if (!created->info.IsValid()) return -EPROTO;
        drm_prime_handle exported{};
        exported.handle = allocation.handle;
        exported.flags = DRM_CLOEXEC | DRM_RDWR;
        exported.fd = -1;
        status = DrmCall(device_.GetFd(), DRM_IOCTL_PRIME_HANDLE_TO_FD, &exported);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=drm_export_dumb domain=errno status=%d\n", status);
            return status;
        }
        created->dmaBuffer.reset(exported.fd);
        drm_mode_fb_cmd2 registered{};
        registered.width = width;
        registered.height = height;
        registered.pixel_format = DRM_FORMAT_ARGB8888;
        registered.handles[0] = allocation.handle;
        registered.pitches[0] = allocation.pitch;
        status = DrmCall(device_.GetFd(), DRM_IOCTL_MODE_ADDFB2, &registered);
        if (status)
        {
            std::fprintf(stderr, "DRM_INIT_FAILURE stage=drm_register_dumb domain=errno status=%d pitch=%u size=%llu\n", status, allocation.pitch, static_cast<unsigned long long>(allocation.size));
            return status;
        }
        created->id = registered.fb_id;
        result = std::move(created);
        return status;
    }

    int GetOrCreateFbId(int source, const DrmBufferInfo &info, std::shared_ptr<DrmFbIdHandle> &result)
    {
        int status = 0;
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
        status = DrmCall(descriptor_->get(), DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime);
        if (status) return status;
        const auto found = cache_.find(prime.handle);
        if (found != cache_.end())
        {
            if (auto existing = found->second.lock())
            {
                if (existing->info != info) return -EINVAL;
                result = std::move(existing);
                return status;
            }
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
        {
            if (entry->second.expired()) entry = cache_.erase(entry);
            else ++entry;
        }
        cache_[prime.handle] = created;
        result = std::move(created);
        return status;
    }

    void Reset()
    {
        cache_.clear();
        descriptor_.reset();
    }
};
