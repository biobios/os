#include "boot_cfg.hpp"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace oz::init {
namespace {

struct StrView {
    const char* ptr{nullptr};
    std::size_t len{0};

    [[nodiscard]] bool empty() const noexcept { return len == 0; }
};

void set_err(BootCfgParseError* err, std::size_t line, const char* reason) noexcept {
    if (err != nullptr) {
        err->line = line;
        err->reason = reason;
    }
}

[[nodiscard]] bool is_ws(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r';
}

[[nodiscard]] StrView trim(StrView sv) noexcept {
    while (sv.len > 0 && is_ws(sv.ptr[0])) {
        ++sv.ptr;
        --sv.len;
    }
    while (sv.len > 0 && is_ws(sv.ptr[sv.len - 1])) {
        --sv.len;
    }
    return sv;
}

[[nodiscard]] bool view_eq(StrView sv, const char* lit) noexcept {
    std::size_t i = 0;
    while (i < sv.len && lit[i] != '\0') {
        if (sv.ptr[i] != lit[i]) {
            return false;
        }
        ++i;
    }
    return i == sv.len && lit[i] == '\0';
}

[[nodiscard]] bool cstr_eq_view(const char* cstr, StrView sv) noexcept {
    std::size_t i = 0;
    while (i < sv.len && cstr[i] != '\0') {
        if (cstr[i] != sv.ptr[i]) {
            return false;
        }
        ++i;
    }
    return i == sv.len && cstr[i] == '\0';
}

[[nodiscard]] bool has_ws(StrView sv) noexcept {
    for (std::size_t i = 0; i < sv.len; ++i) {
        if (is_ws(sv.ptr[i])) {
            return true;
        }
    }
    return false;
}

template <std::size_t N>
[[nodiscard]] bool copy_view(char (&dst)[N], StrView sv) noexcept {
    if (sv.empty() || sv.len >= N) {
        return false;
    }
    for (std::size_t i = 0; i < sv.len; ++i) {
        dst[i] = sv.ptr[i];
    }
    dst[sv.len] = '\0';
    return true;
}

[[nodiscard]] bool find_char(StrView sv, char ch, std::size_t& out_idx) noexcept {
    for (std::size_t i = 0; i < sv.len; ++i) {
        if (sv.ptr[i] == ch) {
            out_idx = i;
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool parse_mem_quota(StrView sv, std::uint64_t& out) noexcept {
    if (sv.empty()) {
        return false;
    }
    std::uint64_t mult = 1ULL;
    const char last = sv.ptr[sv.len - 1];
    std::size_t digits_len = sv.len;
    if (last == 'K' || last == 'k') {
        mult = 1024ULL;
        --digits_len;
    } else if (last == 'M' || last == 'm') {
        mult = 1024ULL * 1024ULL;
        --digits_len;
    } else if (last == 'G' || last == 'g') {
        mult = 1024ULL * 1024ULL * 1024ULL;
        --digits_len;
    }
    if (digits_len == 0) {
        return false;
    }
    std::uint64_t val = 0;
    for (std::size_t i = 0; i < digits_len; ++i) {
        const char c = sv.ptr[i];
        if (c < '0' || c > '9') {
            return false;
        }
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (val > (~std::uint64_t{0} - digit) / 10ULL) {
            return false;
        }
        val = (val * 10ULL) + digit;
    }
    if (mult > 1ULL && val > (~std::uint64_t{0}) / mult) {
        return false;
    }
    out = val * mult;
    return true;
}

[[nodiscard]] bool parse_sched_role(StrView sv, SchedRoleSpec& out) noexcept {
    if (view_eq(sv, "none")) {
        out = SchedRoleSpec::None;
        return true;
    }
    if (view_eq(sv, "host")) {
        out = SchedRoleSpec::Host;
        return true;
    }
    if (view_eq(sv, "ux_seat")) {
        out = SchedRoleSpec::UxSeat;
        return true;
    }
    if (view_eq(sv, "workload")) {
        out = SchedRoleSpec::Workload;
        return true;
    }
    return false;
}

[[nodiscard]] bool parse_bool(StrView sv, bool& out) noexcept {
    if (view_eq(sv, "true") || view_eq(sv, "1") || view_eq(sv, "yes")) {
        out = true;
        return true;
    }
    if (view_eq(sv, "false") || view_eq(sv, "0") || view_eq(sv, "no")) {
        out = false;
        return true;
    }
    return false;
}

[[nodiscard]] bool parse_caps(StrView sv,
                              BootServiceEntry& entry,
                              std::size_t line_no,
                              BootCfgParseError* err) noexcept {
    if (sv.empty()) {
        return true;
    }
    std::size_t pos = 0;
    while (pos <= sv.len) {
        std::size_t end = pos;
        while (end < sv.len && sv.ptr[end] != ',') {
            ++end;
        }
        const StrView tok = trim(StrView{sv.ptr + pos, end - pos});
        if (tok.empty()) {
            set_err(err, line_no, "empty capability token");
            return false;
        }
        if (entry.cap_count >= MAX_SERVICE_CAPS) {
            set_err(err, line_no, "too many capabilities in service");
            return false;
        }
        StrView dest_v = tok;
        StrView src_v = tok;
        std::size_t eq_pos = 0;
        if (find_char(tok, '=', eq_pos)) {
            dest_v = trim(StrView{tok.ptr, eq_pos});
            src_v = trim(StrView{tok.ptr + eq_pos + 1, tok.len - eq_pos - 1});
            if (dest_v.empty() || src_v.empty()) {
                set_err(err, line_no, "malformed cap alias");
                return false;
            }
            std::size_t extra_eq = 0;
            if (find_char(src_v, '=', extra_eq)) {
                set_err(err, line_no, "multiple '=' in cap alias");
                return false;
            }
        }
        if (has_ws(dest_v) || has_ws(src_v)) {
            set_err(err, line_no, "whitespace in cap name");
            return false;
        }
        for (std::uint32_t i = 0; i < entry.cap_count; ++i) {
            if (cstr_eq_view(entry.caps[i].dest_name, dest_v)) {
                set_err(err, line_no, "duplicate capability destination name");
                return false;
            }
        }
        CapSpec& dst = entry.caps[entry.cap_count];
        if (!copy_view(dst.dest_name, dest_v) || !copy_view(dst.src_token, src_v)) {
            set_err(err, line_no, "capability name too long");
            return false;
        }
        ++entry.cap_count;
        if (end == sv.len) {
            break;
        }
        pos = end + 1;
    }
    return true;
}

[[nodiscard]] bool finalize_service(const BootConfig& cfg,
                                    const BootServiceEntry& entry,
                                    std::size_t prev_count,
                                    std::size_t line_no,
                                    BootCfgParseError* err) noexcept {
    if (entry.name[0] == '\0') {
        set_err(err, line_no, "service missing name");
        return false;
    }
    if (entry.binary[0] == '\0') {
        set_err(err, line_no, "service missing binary");
        return false;
    }
    for (std::size_t i = 0; i < prev_count; ++i) {
        std::size_t k = 0;
        bool same = true;
        while (entry.name[k] != '\0' || cfg.services[i].name[k] != '\0') {
            if (entry.name[k] != cfg.services[i].name[k]) {
                same = false;
                break;
            }
            ++k;
        }
        if (same) {
            set_err(err, line_no, "duplicate service name");
            return false;
        }
    }
    return true;
}

} // namespace

bool parse_boot_cfg(const char* data,
                    std::size_t size,
                    BootConfig& out,
                    BootCfgParseError* err) noexcept {
    set_err(err, 0, nullptr);
    std::memset(&out, 0, sizeof(out));
    if (!data && size > 0) {
        set_err(err, 0, "null boot.cfg pointer");
        return false;
    }

    bool in_service = false;
    std::size_t current_idx = 0;
    std::size_t line_no = 0;
    std::size_t offset = 0;

    while (offset < size) {
        std::size_t end = offset;
        while (end < size && data[end] != '\n') {
            ++end;
        }
        ++line_no;
        const StrView line = trim(StrView{data + offset, end - offset});
        offset = (end < size) ? (end + 1) : size;

        if (line.empty() || line.ptr[0] == '#') {
            continue;
        }

        if (line.ptr[0] == '[') {
            if (!view_eq(line, "[service]")) {
                set_err(err, line_no, "unknown section header");
                return false;
            }
            if (in_service) {
                if (!finalize_service(out, out.services[current_idx], current_idx, line_no, err)) {
                    return false;
                }
                ++out.service_count;
            }
            if (out.service_count >= MAX_BOOT_SERVICES) {
                set_err(err, line_no, "too many services");
                return false;
            }
            current_idx = out.service_count;
            std::memset(&out.services[current_idx], 0, sizeof(BootServiceEntry));
            in_service = true;
            continue;
        }

        if (!in_service) {
            set_err(err, line_no, "key-value outside [service] section");
            return false;
        }

        std::size_t eq_idx = 0;
        if (!find_char(line, '=', eq_idx)) {
            set_err(err, line_no, "expected key = value");
            return false;
        }

        const StrView key = trim(StrView{line.ptr, eq_idx});
        const StrView val = trim(StrView{line.ptr + eq_idx + 1, line.len - eq_idx - 1});
        if (key.empty()) {
            set_err(err, line_no, "empty key");
            return false;
        }

        BootServiceEntry& entry = out.services[current_idx];
        if (view_eq(key, "name")) {
            if (has_ws(val) || !copy_view(entry.name, val)) {
                set_err(err, line_no, "invalid service name");
                return false;
            }
        } else if (view_eq(key, "binary")) {
            if (has_ws(val) || !copy_view(entry.binary, val)) {
                set_err(err, line_no, "invalid binary path");
                return false;
            }
        } else if (view_eq(key, "mem_quota")) {
            if (!parse_mem_quota(val, entry.mem_quota)) {
                set_err(err, line_no, "invalid mem_quota");
                return false;
            }
        } else if (view_eq(key, "sched_role")) {
            if (!parse_sched_role(val, entry.sched_role)) {
                set_err(err, line_no, "invalid sched_role");
                return false;
            }
        } else if (view_eq(key, "caps")) {
            if (!parse_caps(val, entry, line_no, err)) {
                return false;
            }
        } else if (view_eq(key, "ready_sync")) {
            if (!parse_bool(val, entry.ready_sync)) {
                set_err(err, line_no, "invalid ready_sync boolean");
                return false;
            }
        } else {
            set_err(err, line_no, "unknown key");
            return false;
        }
    }

    if (in_service) {
        if (!finalize_service(out, out.services[current_idx], current_idx, line_no, err)) {
            return false;
        }
        ++out.service_count;
    }

    return true;
}

} // namespace oz::init
