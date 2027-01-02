#pragma once
#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdint>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <poll.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>
#include "../base/owned_fd.h"

class HttpInstance
{
    Io::Fd lock_;

    static std::string executable(pid_t pid)
    {
        const std::string path = "/proc/" + std::to_string(pid) + "/exe";
        std::array<char, PATH_MAX> buffer;
        const ssize_t count = readlink(path.c_str(), buffer.data(), buffer.size());
        if (count <= 0 || static_cast<size_t>(count) == buffer.size()) return {};
        std::string result(buffer.data(), static_cast<size_t>(count));
        constexpr std::string_view deleted = " (deleted)";
        if (result.ends_with(deleted)) result.resize(result.size() - deleted.size());
        return result;
    }

    static bool sameProgram(std::string_view candidate, std::string_view self)
    {
        if (candidate == self) return true;
        const auto separator = self.rfind('/');
        const auto otherSeparator = candidate.rfind('/');
        if (separator == std::string_view::npos || otherSeparator == std::string_view::npos || candidate.substr(0, otherSeparator) != self.substr(0, separator)) return false;
        const auto name = self.substr(separator + 1);
        const auto otherName = candidate.substr(otherSeparator + 1);
        return (name == "LS_KTool" || name.starts_with("LS_KTool_")) && (otherName == "LS_KTool" || otherName.starts_with("LS_KTool_"));
    }

    static int terminate(const Io::Fd &process, std::chrono::steady_clock::time_point deadline)
    {
        if (syscall(__NR_pidfd_send_signal, process.get(), SIGKILL, nullptr, 0) != 0 && errno != ESRCH) return -errno;
        for (;;)
        {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (remaining <= 0) return -ETIMEDOUT;
            pollfd event{process.get(), POLLIN, 0};
            const int ready = poll(&event, 1, static_cast<int>(remaining));
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) return -errno;
            if (ready == 0) return -ETIMEDOUT;
            return event.revents & POLLIN ? 0 : -EIO;
        }
    }

    static int listeners(const char *path, uint16_t port, std::vector<uint64_t> &inodes)
    {
        errno = 0;
        std::ifstream table(path);
        if (!table) return errno == ENOENT ? 0 : errno ? -errno : -EIO;
        std::string line;
        std::getline(table, line);
        while (std::getline(table, line))
        {
            std::istringstream fields(line);
            std::string slot, local, remote, state, queue, timer, retries;
            uint64_t uid, timeout, inode;
            if (!(fields >> slot >> local >> remote >> state >> queue >> timer >> retries >> uid >> timeout >> inode)) continue;
            if (state != "0A" || inode == 0) continue;
            const auto separator = local.rfind(':');
            if (separator == std::string::npos) continue;
            unsigned parsedPort = 0;
            const auto parsed = std::from_chars(local.data() + separator + 1, local.data() + local.size(), parsedPort, 16);
            if (parsed.ec == std::errc{} && parsed.ptr == local.data() + local.size() && parsedPort == port) inodes.push_back(inode);
        }
        return table.bad() ? -EIO : 0;
    }

    static bool ownsListener(pid_t pid, const std::vector<uint64_t> &inodes)
    {
        const std::string path = "/proc/" + std::to_string(pid) + "/fd";
        const std::unique_ptr<DIR, decltype(&closedir)> descriptors(opendir(path.c_str()), closedir);
        if (!descriptors) return false;
        while (const dirent *entry = readdir(descriptors.get()))
        {
            if (entry->d_name[0] < '0' || entry->d_name[0] > '9') continue;
            struct stat info{};
            if (stat((path + "/" + entry->d_name).c_str(), &info) == 0 && S_ISSOCK(info.st_mode) && std::find(inodes.begin(), inodes.end(), static_cast<uint64_t>(info.st_ino)) != inodes.end()) return true;
        }
        return false;
    }

public:
    int acquire(const char *path)
    {
        lock_.reset(open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600));
        if (lock_.get() < 0) return -errno;
        struct stat info{};
        if (fstat(lock_.get(), &info) != 0) return -errno;
        if (!S_ISREG(info.st_mode) || info.st_uid != geteuid() || info.st_nlink != 1) return -EPERM;

        const std::string self = executable(getpid());
        if (self.empty()) return -EIO;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (;;)
        {
            if (std::chrono::steady_clock::now() >= deadline) return -ETIMEDOUT;
            struct flock request{};
            request.l_type = F_WRLCK;
            request.l_whence = SEEK_SET;
            if (fcntl(lock_.get(), F_SETLK, &request) == 0) return 0;
            if (errno == EINTR) continue;
            if (errno != EACCES && errno != EAGAIN) return -errno;
            if (fcntl(lock_.get(), F_GETLK, &request) != 0) return -errno;
            if (request.l_type == F_UNLCK) continue;
            const pid_t owner = request.l_pid;
            if (owner <= 1 || owner == getpid()) return -EBUSY;

            Io::Fd process(static_cast<int>(syscall(__NR_pidfd_open, owner, 0)));
            if (process.get() < 0)
            {
                if (errno == ESRCH) continue;
                return -errno;
            }
            if (!sameProgram(executable(owner), self)) return -EADDRINUSE;
            request.l_type = F_WRLCK;
            if (fcntl(lock_.get(), F_GETLK, &request) != 0) return -errno;
            if (request.l_type == F_UNLCK || request.l_pid != owner) continue;
            if (const int status = terminate(process, deadline); status != 0) return status;
        }
    }

    int stopLegacyListener(uint16_t port)
    {
        if (lock_.get() < 0) return -EBADF;
        std::vector<uint64_t> inodes;
        if (const int status = listeners("/proc/net/tcp", port, inodes); status != 0) return status;
        if (const int status = listeners("/proc/net/tcp6", port, inodes); status != 0) return status;
        if (inodes.empty()) return 0;
        const std::string self = executable(getpid());
        if (self.empty()) return -EIO;
        const std::unique_ptr<DIR, decltype(&closedir)> processes(opendir("/proc"), closedir);
        if (!processes) return -errno;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (const dirent *entry = readdir(processes.get()))
        {
            const std::string_view name(entry->d_name);
            pid_t pid = 0;
            const auto parsed = std::from_chars(name.data(), name.data() + name.size(), pid);
            if (parsed.ec != std::errc{} || parsed.ptr != name.data() + name.size() || pid <= 1 || pid == getpid()) continue;
            Io::Fd process(static_cast<int>(syscall(__NR_pidfd_open, pid, 0)));
            if (process.get() < 0) continue;
            if (!sameProgram(executable(pid), self) || !ownsListener(pid, inodes)) continue;
            if (const int status = terminate(process, deadline); status != 0) return status;
        }
        inodes.clear();
        if (const int status = listeners("/proc/net/tcp", port, inodes); status != 0) return status;
        if (const int status = listeners("/proc/net/tcp6", port, inodes); status != 0) return status;
        return inodes.empty() ? 0 : -EADDRINUSE;
    }
};