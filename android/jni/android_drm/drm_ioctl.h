#pragma once

#include "logger/logger.h"
#include <cerrno>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <sys/ioctl.h>

inline int DrmCall(int descriptor, unsigned long request, void *argument)
{
    int result;
    do
    {
        result = ioctl(descriptor, request, argument);
    } while (result < 0 && errno == EINTR);
    if (result >= 0) return 0;
    const int status = -errno;
    LS_LOGE_TAG("DRM", "ioctl=0x%lx fd=%d status=%d", request, descriptor, status);
    return status;
}