#pragma once

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

class BytePattern
{
    struct Element
    {
        uint8_t value;
        bool exact;
    };
    std::vector<Element> elements_;

public:
    BytePattern() = default;

    explicit BytePattern(std::span<const uint8_t> bytes)
    {
        elements_.reserve(bytes.size());
        for (uint8_t value : bytes) elements_.push_back({value, true});
    }

    static std::optional<BytePattern> Parse(std::string_view text)
    {
        BytePattern pattern;
        constexpr std::string_view whitespace = " \t\r\n\f\v";
        while (!text.empty())
        {
            const size_t first = text.find_first_not_of(whitespace);
            if (first == std::string_view::npos) break;
            text.remove_prefix(first);
            const size_t end = text.find_first_of(whitespace);
            auto token = text.substr(0, end);
            text.remove_prefix(end == std::string_view::npos ? text.size() : end);
            if (token == "?" || token == "??")
            {
                pattern.elements_.push_back({0, false});
                continue;
            }
            if (token.ends_with('h') || token.ends_with('H')) token.remove_suffix(1);
            unsigned value = 0;
            const auto parsed = std::from_chars(token.data(), token.data() + token.size(), value, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size() || value > 0xFF) return std::nullopt;
            pattern.elements_.push_back({static_cast<uint8_t>(value), true});
        }
        if (pattern.elements_.empty()) return std::nullopt;
        return pattern;
    }

    size_t size() const noexcept
    {
        return elements_.size();
    }

    std::string format() const
    {
        constexpr char hex[] = "0123456789ABCDEF";
        std::string text;
        text.reserve(elements_.size() * 4);
        for (const auto &element : elements_)
        {
            if (!text.empty()) text += ' ';
            if (!element.exact)
            {
                text += "??";
                continue;
            }
            text += hex[element.value >> 4];
            text += hex[element.value & 0x0F];
            text += 'h';
        }
        return text;
    }

    std::optional<size_t> find(std::span<const uint8_t> bytes, size_t start = 0) const noexcept
    {
        if (elements_.empty() || bytes.size() < elements_.size()) return std::nullopt;
        for (size_t offset = start; offset <= bytes.size() - elements_.size(); ++offset)
        {
            size_t index = 0;
            while (index < elements_.size() && (!elements_[index].exact || elements_[index].value == bytes[offset + index])) ++index;
            if (index == elements_.size()) return offset;
        }
        return std::nullopt;
    }

    size_t retainMatching(std::span<const uint8_t> bytes)
    {
        elements_.resize(std::min(elements_.size(), bytes.size()));
        size_t changed = 0;
        for (size_t index = 0; index < elements_.size(); ++index)
        {
            if (!elements_[index].exact || elements_[index].value == bytes[index]) continue;
            elements_[index].exact = false;
            ++changed;
        }
        return changed;
    }
};