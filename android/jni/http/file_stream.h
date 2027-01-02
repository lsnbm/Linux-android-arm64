#pragma once
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <string_view>
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "include/base/owned_fd.h"

namespace Http
{
    class FileStream
    {
        Io::Fd file, directory;
        std::string temporary, destination;
        uint64_t transferred = 0, expected = 0;
        bool upload = false, knownSize = false, overwrite = false;

    public:
        static constexpr std::size_t ChunkSize = 256 * 1024;
        FileStream() = default;
        FileStream(const FileStream &) = delete;
        FileStream &operator=(const FileStream &) = delete;
        ~FileStream()
        {
            if (directory.get() >= 0 && !temporary.empty()) unlinkat(directory.get(), temporary.c_str(), 0);
        }

        uint64_t size() const { return expected; }
        uint64_t bytes() const { return transferred; }

        int open(std::string_view path, bool writing, std::string_view id, bool replace = false, bool hasSize = false, uint64_t size = 0)
        {
            if (file.get() >= 0 || directory.get() >= 0) return -EALREADY;
            if (path.empty() || path.front() != '/' || path.size() >= 4096 || path.find('\0') != std::string_view::npos) return -EINVAL;
            upload = writing;
            knownSize = hasSize;
            expected = size;
            overwrite = replace;
            if (!upload)
            {
                file.reset(::open(std::string(path).c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
                if (file.get() < 0) return -errno;
                struct stat info{};
                if (fstat(file.get(), &info) != 0) return -errno;
                if (!S_ISREG(info.st_mode) || info.st_size < 0) return -EINVAL;
                expected = static_cast<uint64_t>(info.st_size);
                knownSize = true;
                return 0;
            }
            if (id.size() != 32 || id.find_first_not_of("0123456789abcdef") != std::string_view::npos) return -EINVAL;
            const auto separator = path.rfind('/');
            destination = path.substr(separator + 1);
            if (destination.empty() || destination == "." || destination == "..") return -EINVAL;
            directory.reset(::open(std::string(path.substr(0, separator ? separator : 1)).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
            if (directory.get() < 0) return -errno;
            struct stat existing{};
            if (fstatat(directory.get(), destination.c_str(), &existing, AT_SYMLINK_NOFOLLOW) == 0)
            {
                if (!overwrite) return -EEXIST;
                if (!S_ISREG(existing.st_mode)) return -EINVAL;
            }
            else if (errno != ENOENT) return -errno;
            const std::string staging = ".ls-upload-" + std::string(id) + ".part";
            file.reset(openat(directory.get(), staging.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
            if (file.get() < 0) return -errno;
            temporary = staging;
            return 0;
        }

        int read(std::string &block)
        {
            if (upload || file.get() < 0) return -EBADF;
            block.resize(static_cast<std::size_t>(std::min<uint64_t>(ChunkSize, expected - transferred)));
            if (block.empty()) return 0;
            ssize_t count;
            do { count = ::read(file.get(), block.data(), block.size()); } while (count < 0 && errno == EINTR);
            if (count <= 0) return count < 0 ? -errno : -EIO;
            block.resize(count);
            transferred += count;
            return 0;
        }

        int write(std::string_view block)
        {
            if (!upload || file.get() < 0) return -EBADF;
            if (block.empty() || block.size() > ChunkSize || block.size() > std::numeric_limits<uint64_t>::max() - transferred) return -EFBIG;
            if (knownSize && (transferred > expected || block.size() > expected - transferred)) return -EFBIG;
            std::size_t written = 0;
            while (written < block.size())
            {
                const ssize_t count = ::write(file.get(), block.data() + written, block.size() - written);
                if (count < 0 && errno == EINTR) continue;
                if (count <= 0) return count < 0 ? -errno : -EIO;
                written += count;
                transferred += count;
            }
            return 0;
        }

        int finish()
        {
            if (!upload || file.get() < 0 || temporary.empty()) return -EBADF;
            if (knownSize && transferred != expected) return -EINVAL;
            int status;
            do { status = fsync(file.get()); } while (status != 0 && errno == EINTR);
            if (status != 0) return -errno;
            if (overwrite)
            {
                if (renameat(directory.get(), temporary.c_str(), directory.get(), destination.c_str()) != 0) return -errno;
            }
            else
            {
                if (syscall(__NR_renameat2, directory.get(), temporary.c_str(), directory.get(), destination.c_str(), RENAME_NOREPLACE) != 0) return -errno;
            }
            temporary.clear();
            return 0;
        }
    };
}