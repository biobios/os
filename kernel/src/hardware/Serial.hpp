#pragma once

#include <cstdint>
#include <cstddef>

namespace oz::hardware {

class Serial {
public:
    static void init();
    static void enableLocking() noexcept;
    static void writeChar(char c);
    static void writeString(const char* str);
    static void writeStringUnlocked(const char* str) noexcept;
};

}  // namespace oz::hardware
