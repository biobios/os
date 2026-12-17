#pragma once

#include <cstdint>
#include <cstddef>

namespace oz::hardware {

class Serial {
public:
    static void init();
    static void writeChar(char c);
    static void writeString(const char* str);
};

}  // namespace oz::hardware
