#include "arch/x86_64/SyscallInit.hpp"
#include "arch/x86_64/TrapFrame.hpp"
#include "hardware/x86_64.hpp"

namespace oz {

void initSyscall() {
    // EFER.NXE (bit 11) is enabled during early boot; preserve it while enabling SCE (bit 0).
    std::uint64_t efer = oz::x86_64::readMSR(oz::x86_64::MSR_EFER);
    oz::x86_64::writeMSR(oz::x86_64::MSR_EFER, efer | (1ULL << 11) | 1ULL);

    std::uint64_t star = (static_cast<std::uint64_t>(oz::x86_64::USER_CS32) << 48) |
                         (static_cast<std::uint64_t>(oz::x86_64::KERNEL_CS) << 32);
    oz::x86_64::writeMSR(oz::x86_64::MSR_STAR, star);

    oz::x86_64::writeMSR(oz::x86_64::MSR_LSTAR, reinterpret_cast<std::uint64_t>(syscall_entry));
    // Mask TF(8), IF(9), DF(10), IOPL(12..13), NT(14), RF(16), AC(18)
    oz::x86_64::writeMSR(oz::x86_64::MSR_FMASK, 0x57700);
}

} // namespace oz
