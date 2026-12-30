#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

class BufferPool
{
    std::vector<std::unique_ptr<uint8_t[]>> storage_;
    std::vector<uint8_t *> available_;
    std::mutex mutex_;
    std::condition_variable ready_;

public:
    class Lease
    {
        friend class BufferPool;
        BufferPool &pool_;
        uint8_t *data_;

        Lease(BufferPool &pool, uint8_t *data) : pool_(pool), data_(data)
        {
        }

    public:
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;

        ~Lease()
        {
            {
                std::lock_guard lock(pool_.mutex_);
                pool_.available_.push_back(data_);
            }
            pool_.ready_.notify_one();
        }

        uint8_t *data() const noexcept
        {
            return data_;
        }
    };

    BufferPool(size_t count, size_t bufferSize)
    {
        if (count == 0 || bufferSize == 0) throw std::invalid_argument("empty buffer pool");
        storage_.reserve(count);
        available_.reserve(count);
        for (size_t index = 0; index < count; ++index)
        {
            storage_.push_back(std::make_unique<uint8_t[]>(bufferSize));
            available_.push_back(storage_.back().get());
        }
    }

    BufferPool(const BufferPool &) = delete;
    BufferPool &operator=(const BufferPool &) = delete;

    [[nodiscard]] Lease acquire()
    {
        std::unique_lock lock(mutex_);
        while (available_.empty()) ready_.wait(lock);
        uint8_t *buffer = available_.back();
        available_.pop_back();
        return Lease(*this, buffer);
    }
};