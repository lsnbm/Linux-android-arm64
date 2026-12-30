#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>

enum class FloatRounding
{
    Rounded,
    Truncated,
    Extreme,
    Exact
};

struct FloatRange
{
    double lower = 0;
    double upper = 0;
    bool enabled = false;
};

inline long double DecimalStep(std::string_view text)
{
    if (text.find_first_of("xXpP") != std::string_view::npos) return 0;
    const size_t exponentPosition = text.find_first_of("eE");
    const auto mantissa = text.substr(0, exponentPosition);
    const size_t decimalPosition = mantissa.find('.');
    const size_t digits = decimalPosition == std::string_view::npos ? 0 : mantissa.size() - decimalPosition - 1;
    const long double exponent = exponentPosition == std::string_view::npos ? 0 : std::strtold(std::string(text.substr(exponentPosition + 1)).c_str(), nullptr);
    return std::pow(10.0L, exponent - static_cast<long double>(digits));
}

template <typename T> FloatRange MakeFloatRange(long double center, long double step, FloatRounding rounding)
{
    static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
    if (rounding == FloatRounding::Exact || !std::isfinite(center) || !std::isfinite(step) || step <= 0) return {};

    const long double radius = rounding == FloatRounding::Rounded ? step / 2 : step;
    long double lower = center - radius;
    long double upper = center + radius;
    bool lowerOpen = false;
    bool upperOpen = rounding != FloatRounding::Extreme;
    if (rounding == FloatRounding::Truncated)
    {
        // Truncation toward zero maps -1.2 with step 0.1 to (-1.3, -1.2].
        // Use signbit so a negative-zero center follows the same direction.
        if (std::signbit(center))
        {
            upper = center;
            lowerOpen = true;
            upperOpen = false;
        }
        else lower = center;
    }

    T first = static_cast<T>(std::clamp(lower, static_cast<long double>(std::numeric_limits<T>::lowest()), static_cast<long double>(std::numeric_limits<T>::max())));
    T last = static_cast<T>(std::clamp(upper, static_cast<long double>(std::numeric_limits<T>::lowest()), static_cast<long double>(std::numeric_limits<T>::max())));
    if (static_cast<long double>(first) < lower || (lowerOpen && static_cast<long double>(first) == lower)) first = std::nextafter(first, std::numeric_limits<T>::infinity());
    if (static_cast<long double>(last) > upper || (upperOpen && static_cast<long double>(last) == upper)) last = std::nextafter(last, -std::numeric_limits<T>::infinity());
    return {first, last, first <= last};
}