#pragma once

#include "io/owned_fd.h"
#include <cerrno>
#include <linux/sync_file.h>
#include <poll.h>
#include <sys/ioctl.h>

namespace Io
{
    inline int FenceStatus(const Fd &fence, int timeout, bool &completed)
    {
        int status = 0;
        completed = false;
        if (fence.get() < 0) return -EINVAL;
        pollfd event{fence.get(), POLLIN, 0};
        const int ready = poll(&event, 1, timeout);
        if (ready < 0) return errno == EINTR ? -EINPROGRESS : -errno;
        if (!ready) return -EINPROGRESS;
        if (event.revents & POLLNVAL) return -EBADF;
        if (!(event.revents & (POLLIN | POLLERR))) return -EIO;
        sync_file_info info{};
        if (ioctl(fence.get(), SYNC_IOC_FILE_INFO, &info) < 0) return -errno;
        if (!info.status) return -EINPROGRESS;
        // 负状态也是终止完成；等待未结束或查询失败则不能据此回收帧。
        completed = true;
        if (info.status < 0) return info.status;
        return status;
    }
} // namespace Io