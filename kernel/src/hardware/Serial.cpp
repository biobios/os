#include "hardware/Serial.hpp"
#include "hardware/x86_64.hpp"
#include "utils/Spinlock.hpp"

namespace oz::hardware {

namespace {

constexpr std::uint16_t COM1_PORT = 0x3f8;
Spinlock g_serial_lock{LockRank::Rank7_HwLeaf, "serial_hw"};
bool     g_serial_lock_enabled{false};

void write_char_unlocked(char c) noexcept {
    // Wait until the transmit buffer is empty (bounded timeout)
    for (std::uint32_t i = 0; i < 1000000U; ++i) {
        if ((oz::x86_64::readIO8(COM1_PORT + 5) & 0x20) != 0) {
            break;
        }
        __asm__ volatile("pause");
    }
    oz::x86_64::writeIO8(COM1_PORT, c);
}

void write_string_unlocked(const char* str) noexcept {
    if (!str) return;
    while (*str) {
        write_char_unlocked(*str);
        ++str;
    }
}

} // namespace

void Serial::init() {
    oz::x86_64::writeIO8(COM1_PORT + 1, 0x00); // Disable all interrupts
    oz::x86_64::writeIO8(COM1_PORT + 3, 0x80); // Enable DLAB (set baud rate divisor)
    oz::x86_64::writeIO8(COM1_PORT + 0, 0x01); // Set divisor to 1 (lo byte) 115200 baud
    oz::x86_64::writeIO8(COM1_PORT + 1, 0x00); //                  (hi byte)
    oz::x86_64::writeIO8(COM1_PORT + 3, 0x03); // 8 bits, no parity, one stop bit
    oz::x86_64::writeIO8(COM1_PORT + 2, 0xC7); // Enable FIFO, clear them, with 14-byte threshold
    oz::x86_64::writeIO8(COM1_PORT + 4, 0x0B); // IRQs enabled, RTS/DSR set
}

void Serial::enableLocking() noexcept {
    g_serial_lock_enabled = true;
}

void Serial::writeChar(char c) {
    if (g_serial_lock_enabled) {
        SpinlockGuard g(g_serial_lock);
        write_char_unlocked(c);
        return;
    }
    write_char_unlocked(c);
}

void Serial::writeString(const char* str) {
    if (!str) return;
    if (g_serial_lock_enabled) {
        SpinlockGuard g(g_serial_lock);
        write_string_unlocked(str);
        return;
    }
    write_string_unlocked(str);
}

void Serial::writeStringUnlocked(const char* str) noexcept {
    write_string_unlocked(str);
}

}  // namespace oz::hardware
