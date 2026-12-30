#pragma once

#include <array>
#include <cstddef>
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

struct FrameSequence
{
    size_t pending_count = 0;
    std::array<int, 4> pending{-1, -1, -1, -1};
    int displayed = -1;
    size_t next = 0;
    uint64_t presented = 0;

    constexpr bool Contains(int index) const
    {
        if (index == displayed) return true;
        for (size_t offset = 0; offset < pending_count; ++offset)
            if (pending[offset] == index) return true;
        return false;
    }

    constexpr int Acquire(size_t count, int inFlight, int queued) const
    {
        if (queued >= 0 || count > pending.size()) return -1;
        for (size_t offset = 0; offset < count; ++offset)
        {
            const int index = static_cast<int>((next + offset) % count);
            if (!Contains(index) && index != inFlight) return index;
        }
        return -1;
    }

    constexpr bool Submit(size_t index, size_t count)
    {
        if (!count || count > pending.size() || index >= count || pending_count >= pending.size() || Contains(static_cast<int>(index))) return false;
        pending[pending_count++] = static_cast<int>(index);
        next = (index + 1) % count;
        return true;
    }

    // 终止错误同样移出队首；只有成功完成才替换显示 buffer 并增加上屏计数。
    constexpr void Complete(size_t index, size_t count, bool success)
    {
        if (!count || index >= count || !pending_count || pending[0] != static_cast<int>(index)) return;
        for (size_t offset = 1; offset < pending_count; ++offset) pending[offset - 1] = pending[offset];
        pending[--pending_count] = -1;
        if (success)
        {
            displayed = static_cast<int>(index);
            ++presented;
        }
    }

    constexpr void Detach()
    {
        displayed = -1;
        pending_count = 0;
        pending.fill(-1);
    }

    constexpr void ResetBuffers()
    {
        next = 0;
        Detach();
    }
};
