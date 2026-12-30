#pragma once

#include <cstdint>

struct SignedOffset
{
    bool negative;
    uint64_t magnitude;

    static constexpr SignedOffset Difference(uint64_t value, uint64_t origin) noexcept
    {
        return value < origin ? SignedOffset{true, origin - value} : SignedOffset{false, value - origin};
    }

    static constexpr SignedOffset FromSigned(int64_t value) noexcept
    {
        return {value < 0, value < 0 ? -static_cast<uint64_t>(value) : static_cast<uint64_t>(value)};
    }
};