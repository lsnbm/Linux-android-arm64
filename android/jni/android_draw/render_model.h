#pragma once

#include <cstdint>

struct RenderExtent
{
    uint32_t width = 0;
    uint32_t height = 0;

    constexpr bool IsValid() const
    {
        return width > 0 && height > 0;
    }

    constexpr bool operator==(const RenderExtent &) const = default;
};

struct DisplayGeometry
{
    uint32_t width = 0;
    uint32_t height = 0;
    int orientation = 0;

    constexpr bool IsValid() const
    {
        return RenderExtent{width, height}.IsValid() && orientation >= 0 && orientation < 4;
    }

    constexpr RenderExtent GetExtent() const
    {
        return orientation % 2 ? RenderExtent{height, width} : RenderExtent{width, height};
    }
};
