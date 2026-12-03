#pragma once

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace Intervals
{
    template <typename T> constexpr void Merge(std::vector<std::pair<T, T>> &intervals)
    {
        std::sort(intervals.begin(), intervals.end());
        size_t count = 0;
        for (const auto &interval : intervals)
        {
            if (interval.first >= interval.second) continue;
            if (count == 0 || interval.first > intervals[count - 1].second)
                intervals[count++] = interval;
            else
                intervals[count - 1].second = std::max(intervals[count - 1].second, interval.second);
        }
        intervals.resize(count);
    }

    template <typename T> constexpr bool Contains(const std::vector<std::pair<T, T>> &intervals, T value)
    {
        const auto interval = std::ranges::upper_bound(intervals, value, {}, &std::pair<T, T>::second);
        return interval != intervals.end() && value >= interval->first;
    }
}