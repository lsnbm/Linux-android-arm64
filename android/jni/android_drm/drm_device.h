#pragma once

#include "drm_ioctl.h"
#include "io/owned_fd.h"
#include <fcntl.h>
#include <memory>

class DrmDevice
{
    std::shared_ptr<const Io::Fd> descriptor_;

public:
    int GetFd() const
    {
        return descriptor_ ? descriptor_->get() : -1;
    }

    std::shared_ptr<const Io::Fd> ShareFd() const
    {
        return descriptor_;
    }

    int Open()
    {
        int status = 0;
        if (GetFd() >= 0) return -EALREADY;
        auto descriptor = std::make_shared<Io::Fd>(::open("/dev/dri/card0", O_RDWR | O_CLOEXEC));
        if (descriptor->get() < 0) return -errno;
        drm_set_client_cap atomic{};
        atomic.capability = DRM_CLIENT_CAP_ATOMIC;
        atomic.value = 1;
        status = DrmCall(descriptor->get(), DRM_IOCTL_SET_CLIENT_CAP, &atomic);
        if (!status) descriptor_ = std::move(descriptor);
        return status;
    }

    void Close()
    {
        descriptor_.reset();
    }
};
