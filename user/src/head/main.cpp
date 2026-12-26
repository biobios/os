#include "syscall.hpp"
#include "../common/ipc/StartupInfo.hpp"
#include "../common/ipc/io.hpp"

// Sandboxed Process Manifest: No ambient VFS root authority
OZ_MANIFEST((oz::ProcessManifest{
    .magic = oz::ProcessManifest::MAGIC,
    .version = 1,
    .provides = 0,
    .required = static_cast<std::uint32_t>(oz::ServiceId::CONSOLE),
    .device_needed = oz::DeviceRequirement::NONE,
    .needs_untyped = false,
    .default_data_dir = {}
}));

extern "C" void oz_main(const oz::ProcessStartupInfo* info) {
    oz::LocalNamespace::init(info);

    auto stdout_h = oz::io::FileHandle::from_role(oz::CapRole::STDOUT);
    oz::io::FileHandle in_h{};

    std::uint32_t argc = oz::LocalNamespace::get_argc();
    std::size_t max_lines = 10;

    if (argc > 1) {
        const char* target_name = oz::LocalNamespace::get_argv(1);
        in_h = oz::io::FileHandle::from_name(target_name);
        if (!in_h.is_valid()) {
            in_h = oz::io::FileHandle::from_role(oz::CapRole::STDIN);
        }
    } else {
        in_h = oz::io::FileHandle::from_role(oz::CapRole::STDIN);
    }

    if (!in_h.is_valid()) {
        oz::sys_write("head: No valid input capability provided\n\r");
        oz::sys_exit(1);
    }

    char buf[1];
    std::size_t line_count = 0;
    while (line_count < max_lines) {
        auto res = in_h.read(buf, 1);
        if (!res.is_ok() || res.value() == 0) break; // EOF or error
        stdout_h.write(buf, 1);
        if (buf[0] == '\n') {
            line_count++;
        }
    }

    oz::sys_exit(0);
}
