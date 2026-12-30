#pragma once

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

template <typename T> class ValueWindow
{
    static_assert(std::is_trivially_copyable_v<T> && std::is_default_constructible_v<T>);

    std::array<uint8_t, sizeof(T) - 1> tail_{};
    size_t tailSize_ = 0;
    uintptr_t previousEnd_ = 0;

public:
    template <typename Process> void process(uintptr_t address, const uint8_t *buffer, size_t size, size_t alignment, Process &&processValue)
    {
        assert(alignment != 0);
        if (size == 0) return;
        if (address != previousEnd_) tailSize_ = 0;

        const uintptr_t base = address - tailSize_;
        for (size_t offset = (alignment - base % alignment) % alignment; offset < tailSize_ && sizeof(T) - (tailSize_ - offset) <= size; offset += alignment)
        {
            T value;
            const size_t prefixSize = tailSize_ - offset;
            std::memcpy(&value, tail_.data() + offset, prefixSize);
            std::memcpy(reinterpret_cast<uint8_t *>(&value) + prefixSize, buffer, sizeof(T) - prefixSize);
            processValue(base + offset, value);
        }

        for (size_t offset = (alignment - address % alignment) % alignment; offset <= size && sizeof(T) <= size - offset; offset += alignment)
        {
            T value;
            std::memcpy(&value, buffer + offset, sizeof(T));
            processValue(address + offset, value);
        }

        if constexpr (sizeof(T) > 1)
        {
            if (size >= tail_.size())
            {
                tailSize_ = tail_.size();
                std::memcpy(tail_.data(), buffer + size - tailSize_, tailSize_);
            }
            else
            {
                const size_t retained = std::min(tailSize_, tail_.size() - size);
                std::memmove(tail_.data(), tail_.data() + tailSize_ - retained, retained);
                std::memcpy(tail_.data() + retained, buffer, size);
                tailSize_ = retained + size;
            }
        }
        previousEnd_ = address + size;
    }
};