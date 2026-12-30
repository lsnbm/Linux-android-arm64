#pragma once
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

namespace MemUtils
{
    inline std::optional<std::uint64_t> ParseUInt64(std::string_view text, int base = 0)
    {
        if (text.empty()) return std::nullopt;

        const auto first = text.find_first_not_of(" \t\r\n\f\v");
        if (first == std::string_view::npos || text[first] == '-') return std::nullopt;

        std::string temp(text);
        char *end = nullptr;
        errno = 0;
        const auto value = std::strtoull(temp.c_str(), &end, base);
        if (errno != 0 || end != temp.data() + temp.size()) return std::nullopt;
        return static_cast<std::uint64_t>(value);
    }

    inline std::optional<__uint128_t> ParseUInt128(std::string_view text, int base = 0)
    {
        if (text.empty()) return std::nullopt;

        if ((base == 0 || base == 16) && text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        {
            base = 16;
            text.remove_prefix(2);
        }
        if (base == 0) base = 10;

        const auto baseValue = static_cast<__uint128_t>(base);
        __uint128_t value = 0;
        for (const char ch : text)
        {
            int digit = -1;
            if (ch >= '0' && ch <= '9') digit = ch - '0';
            else if (base == 16 && ch >= 'a' && ch <= 'f') digit = ch - 'a' + 10;
            else if (base == 16 && ch >= 'A' && ch <= 'F') digit = ch - 'A' + 10;

            if (digit < 0 || digit >= base) return std::nullopt;
            const auto digitValue = static_cast<__uint128_t>(digit);
            if (value > (~static_cast<__uint128_t>(0) - digitValue) / baseValue) return std::nullopt;
            value = value * baseValue + digitValue;
        }
        return value;
    }
}