#pragma once

#include "logger/logger.h"
#include <cerrno>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <sys/ioctl.h>

inline int DrmCall(int descriptor, unsigned long request, void *argument)
{
    int status = 0;
    do
    {
        status = ioctl(descriptor, request, argument);
    } while (status < 0 && errno == EINTR);
    if (status >= 0) status = 0;
    else status = -errno;
    if (status) LS_LOGE_TAG("DRM", "ioctl=0x%lx fd=%d status=%d", request, descriptor, status);
    return status;
}
