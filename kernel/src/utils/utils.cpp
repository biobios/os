#include "utils/utils.hpp"
#include "hardware/Serial.hpp"

void oz::utils::to_hex(std::uint64_t num, char* str) {
    std::int64_t i;
    std::uint64_t halfByte;
    for(i = 2*sizeof(num) - 1; i >= 0; i--){
        halfByte = num & 0x000000000000000F;
        if(halfByte >= 10){
            str[i] = ('A' + halfByte - 0xA);
        }else{
            str[i] = ('0' + halfByte);
        }
        num = num >> 4;
    }

    str[2*sizeof(num)] = '\0';
}


void dprint(const char* str) {
    oz::hardware::Serial::writeString(str);
}

void dprint_hex(std::uint64_t val) {
    char buf[19];
    oz::utils::to_hex(val, buf);
    dprint(buf);
}

void dprint_dec(std::uint64_t val) {
    if (val == 0) {
        dprint("0");
        return;
    }
    char buf[24];
    int idx = 22;
    buf[23] = '\0';
    while (val > 0) {
        buf[idx--] = '0' + (val % 10);
        val /= 10;
    }
    dprint(&buf[idx + 1]);
}

// void write(const char* str) {
//     kernelPtr->g.clearScreen();
    
//     std::uint64_t x = 0;
//     while(*str != '\0'){
//         switch (*str)
//         {
//         case '\r':
//         case '\n':
//             break;
//         default:
//             if((*str < ' ') || (*str > '~'))break;
//             kernelPtr->g.drawCharacter(*str, x, 0);
//             x += 8 + LETTER_SPACING;
//             break;
//         }
//         str++;
//     }
// }

void abort() {

    dprint("\nabort\n");

    while(true){
        __asm__ volatile("cli; hlt");
    }
}

#if defined(__clang__)
extern "C" __attribute__((no_builtin("memset"))) void* memset(void* s, int c, std::size_t n) {
    unsigned char* p = static_cast<unsigned char*>(s);
    while (n--) {
        *p++ = static_cast<unsigned char>(c);
    }
    return s;
}
#else
extern "C" void* memset(void* s, int c, std::size_t n) {
    volatile unsigned char* p = static_cast<volatile unsigned char*>(s);
    while (n--) {
        *p++ = static_cast<unsigned char>(c);
    }
    return s;
}
#endif

