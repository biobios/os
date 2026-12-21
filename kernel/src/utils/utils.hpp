#pragma once

#include <cstdint>
#include <cstddef>

namespace binary_units{
    constexpr std::uint64_t operator"" _Ki (std::uint64_t num){
        return num * 1024;
    }

    constexpr std::uint64_t operator"" _Mi (std::uint64_t num){
        return num * 1024_Ki;
    }

    constexpr std::uint64_t operator"" _Gi (std::uint64_t num){
        return num * 1024_Mi;
    }

}
void dprint(const char* str);
void dprint_hex(std::uint64_t val);
void dprint_dec(std::uint64_t val);

void abort();

namespace oz{
    [[noreturn]] void kernel_panic(const char* msg);

    namespace utils{
        using LogSinkFn = void (*)(const char*);
        void set_log_sink(LogSinkFn fn);

        void to_hex(std::uint64_t num, char* str);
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
