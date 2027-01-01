#pragma once
#include <array>
#include <cerrno>
#include <string>
#include <string_view>
#define UI OpenSSL_UI
#include <openssl/crypto.h>
#include <openssl/rand.h>
#undef UI

namespace Http
{
    class AccessKey
    {
        std::string key;

    public:
        int init()
        {
            if (!key.empty()) return 0;
            std::array<unsigned char, 32> random{};
            if (RAND_bytes(random.data(), random.size()) != 1) return -EIO;
            constexpr std::string_view digits = "0123456789abcdef";
            key.reserve(random.size() * 2);
            for (unsigned char byte : random)
            {
                key.push_back(digits[byte >> 4]);
                key.push_back(digits[byte & 15]);
            }
            return 0;
        }

        const std::string &value() const { return key; }

        bool accepts(std::string_view authorization) const
        {
            constexpr std::string_view scheme = "bearer ";
            if (key.empty() || authorization.size() != scheme.size() + key.size()) return false;
            for (std::size_t index = 0; index < scheme.size(); ++index)
            {
                char letter = authorization[index];
                if (letter >= 'A' && letter <= 'Z') letter += 'a' - 'A';
                if (letter != scheme[index]) return false;
            }
            return CRYPTO_memcmp(authorization.data() + scheme.size(), key.data(), key.size()) == 0;
        }
    };
}