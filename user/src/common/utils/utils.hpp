#pragma once

#include <cstdint>
#include <cstddef>

namespace binary_units{
    constexpr std::uint64_t operator"" _Ki (unsigned long long num){
        return num * 1024;
    }

    constexpr std::uint64_t operator"" _Mi (unsigned long long num){
        return num * 1024_Ki;
    }

    constexpr std::uint64_t operator"" _Gi (unsigned long long num){
        return num * 1024_Mi;
    }

}

void dprint(const char* str);

// void write(const char* str);

void abort();

namespace oz{
    namespace utils{
        void to_hex(unsigned long long num, char* str);
        constexpr std::uint64_t exponentiate(std::uint64_t base, std::uint64_t exponent){
            std::uint64_t result = 1;
            for(std::size_t i = 0; i < exponent; i++){
                result *= base;
            }
            return result;
        }
        inline char toupper(char c) {
            if (c >= 'a' && c <= 'z') return static_cast<char>(c - 32);
            return c;
        }
    }
}
