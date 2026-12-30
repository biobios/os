#pragma once

namespace oz::rt {

// Runs all constructors in .init_array once (idempotent and thread-safe).
void run_init_array() noexcept;

} // namespace oz::rt
