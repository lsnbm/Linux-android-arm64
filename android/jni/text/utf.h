#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

// 保留内嵌 NUL；合法代理对编码为四字节 UTF-8，孤立代理项替换为 U+FFFD。
inline std::string Utf16ToUtf8(const std::u16string &str16)
{
    std::string str8;
    str8.reserve(str16.length() * 3);
    for (std::size_t i = 0; i < str16.size(); ++i)
    {
        uint32_t c = str16[i];
        if (c >= 0xD800 && c <= 0xDBFF)
        {
            if (i + 1 < str16.size() && str16[i + 1] >= 0xDC00 && str16[i + 1] <= 0xDFFF)
            {
                c = 0x10000 + ((c - 0xD800) << 10) + (str16[++i] - 0xDC00);
            }
            else c = 0xFFFD;
        }
        else if (c >= 0xDC00 && c <= 0xDFFF) c = 0xFFFD;

        if (c < 0x80)
        {
            str8.push_back(static_cast<char>(c));
        }
        else if (c < 0x800)
        {
            str8.push_back(static_cast<char>((c >> 6) | 0xC0));
            str8.push_back(static_cast<char>((c & 0x3F) | 0x80));
        }
        else if (c < 0x10000)
        {
            str8.push_back(static_cast<char>((c >> 12) | 0xE0));
            str8.push_back(static_cast<char>(((c >> 6) & 0x3F) | 0x80));
            str8.push_back(static_cast<char>((c & 0x3F) | 0x80));
        }
        else
        {
            str8.push_back(static_cast<char>((c >> 18) | 0xF0));
            str8.push_back(static_cast<char>(((c >> 12) & 0x3F) | 0x80));
            str8.push_back(static_cast<char>(((c >> 6) & 0x3F) | 0x80));
            str8.push_back(static_cast<char>((c & 0x3F) | 0x80));
        }
    }
    return str8;
}