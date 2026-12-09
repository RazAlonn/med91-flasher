#include "j2534_discovery.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace med9 {
namespace {

class RegKeyGuard {
public:
    RegKeyGuard() = default;
    explicit RegKeyGuard(HKEY key) noexcept : key_(key) {}
    ~RegKeyGuard() {
        reset();
    }

    RegKeyGuard(const RegKeyGuard&) = delete;
    RegKeyGuard& operator=(const RegKeyGuard&) = delete;
    RegKeyGuard(RegKeyGuard&&) = delete;
    RegKeyGuard& operator=(RegKeyGuard&&) = delete;

    [[nodiscard]] HKEY get() const noexcept {
        return key_;
    }

    [[nodiscard]] HKEY* put() noexcept {
        reset();
        return &key_;
    }

    void reset() noexcept {
        if (key_ != nullptr) {
            (void)RegCloseKey(key_);
            key_ = nullptr;
        }
    }

private:
    HKEY key_ = nullptr;
};

std::string to_lower_ascii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string wide_to_utf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    if (written <= 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(written));
    return out;
}

std::wstring utf8_to_wide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    const int written = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    if (written <= 0) {
        return {};
    }
    out.resize(static_cast<std::size_t>(written));
    return out;
}

std::optional<std::wstring> query_reg_string(HKEY key, const wchar_t* value_name) {
    DWORD type = 0;
    DWORD byte_len = 0;
    const LSTATUS probe = RegQueryValueExW(key, value_name, nullptr, &type, nullptr, &byte_len);
    if (probe != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ) || byte_len == 0U) {
        return std::nullopt;
    }

    const std::size_t wchar_count = (static_cast<std::size_t>(byte_len) + sizeof(wchar_t) - 1U) / sizeof(wchar_t);
    std::wstring raw(wchar_count + 1U, L'\0');
    DWORD actual_bytes = static_cast<DWORD>(raw.size() * sizeof(wchar_t));
    const LSTATUS rc = RegQueryValueExW(
        key,
        value_name,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(raw.data()),
        &actual_bytes);
    if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
        return std::nullopt;
    }

    const std::size_t valid_wchars = std::min(raw.size(), static_cast<std::size_t>(actual_bytes) / sizeof(wchar_t));
    raw.resize(valid_wchars);
    if (const std::size_t nul = raw.find(L'\0'); nul != std::wstring::npos) {
        raw.resize(nul);
    }
    if (raw.empty()) {
        return std::nullopt;
    }

    if (type == REG_EXPAND_SZ) {
        const DWORD expanded_len = ExpandEnvironmentStringsW(raw.c_str(), nullptr, 0);
        if (expanded_len <= 1U) {
            return std::nullopt;
        }
        std::wstring expanded(static_cast<std::size_t>(expanded_len), L'\0');
        const DWORD written = ExpandEnvironmentStringsW(raw.c_str(), expanded.data(), expanded_len);
        if (written <= 1U || written > expanded_len) {
            return std::nullopt;
        }
        expanded.resize(static_cast<std::size_t>(written));
        if (const std::size_t nul = expanded.find(L'\0'); nul != std::wstring::npos) {
            expanded.resize(nul);
        }
        if (expanded.empty()) {
            return std::nullopt;
        }
        return expanded;
    }

    return raw;
}

std::optional<std::uint32_t> query_reg_dword(HKEY key, const wchar_t* value_name) {
    DWORD type = 0;
    DWORD val = 0;
    DWORD byte_len = sizeof(val);
    const LSTATUS rc = RegQueryValueExW(
        key,
        value_name,
        nullptr,
        &type,
        reinterpret_cast<LPBYTE>(&val),
        &byte_len);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || byte_len != sizeof(val)) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(val);
}

int driver_priority(const J2534Driver& drv) {
    const std::string low_path = to_lower_ascii(drv.dll_path);
    const std::size_t slash = low_path.find_last_of("\\/");
    const std::string_view base =
        (slash == std::string::npos) ? std::string_view{low_path} : std::string_view{low_path}.substr(slash + 1U);
    if (base == "op20pt32.dll") {
        return 0;
    }
    const std::string low_name = to_lower_ascii(drv.name);
    if (low_name.find("openport") != std::string::npos ||
        low_name.find("tactrix") != std::string::npos ||
        low_path.find("openport") != std::string::npos ||
        low_path.find("tactrix") != std::string::npos) {
        return 1;
    }
    return 2;
}

} // namespace

bool driver_dll_exists(std::string_view dll_path) noexcept {
    try {
        if (dll_path.empty()) {
            return false;
        }
        const std::wstring wide = utf8_to_wide(dll_path);
        if (wide.empty()) {
            return false;
        }
        std::error_code ec;
        return std::filesystem::is_regular_file(std::filesystem::path{wide}, ec) && !ec;
    } catch (...) {
        return false;
    }
}

std::vector<J2534Driver> sort_j2534_drivers(std::vector<J2534Driver> drivers) {
    std::vector<J2534Driver> deduped;
    deduped.reserve(drivers.size());
    std::set<std::string> seen_paths;

    for (auto& drv : drivers) {
        if (drv.dll_path.empty()) {
            continue;
        }
        const std::string key = to_lower_ascii(drv.dll_path);
        if (seen_paths.insert(key).second) {
            if (drv.name.empty()) {
                drv.name = drv.dll_path;
            }
            deduped.push_back(std::move(drv));
        }
    }

    std::sort(deduped.begin(), deduped.end(), [](const J2534Driver& a, const J2534Driver& b) {
        const int pa = driver_priority(a);
        const int pb = driver_priority(b);
        if (pa != pb) {
            return pa < pb;
        }
        const std::string na = to_lower_ascii(a.name);
        const std::string nb = to_lower_ascii(b.name);
        if (na != nb) {
            return na < nb;
        }
        return to_lower_ascii(a.dll_path) < to_lower_ascii(b.dll_path);
    });

    return deduped;
}

std::vector<J2534Driver> discover_j2534_drivers() {
    RegKeyGuard root;
    const LSTATUS open_rc = RegOpenKeyExW(
        HKEY_LOCAL_MACHINE,
        L"SOFTWARE\\PassThruSupport.04.04",
        0,
        KEY_READ | KEY_WOW64_32KEY,
        root.put());
    if (open_rc != ERROR_SUCCESS) {
        return {};
    }

    std::vector<J2534Driver> found;
    constexpr DWORD kMaxSubkeys = 256U;
    std::array<wchar_t, 256> name_buf{};

    for (DWORD idx = 0; idx < kMaxSubkeys; ++idx) {
        DWORD name_len = static_cast<DWORD>(name_buf.size());
        const LSTATUS enum_rc = RegEnumKeyExW(
            root.get(), idx, name_buf.data(), &name_len, nullptr, nullptr, nullptr, nullptr);
        if (enum_rc == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (enum_rc != ERROR_SUCCESS) {
            continue;
        }

        const std::wstring subkey_name(name_buf.data(), static_cast<std::size_t>(name_len));
        RegKeyGuard subkey;
        const LSTATUS sub_rc = RegOpenKeyExW(
            root.get(), subkey_name.c_str(), 0, KEY_READ | KEY_WOW64_32KEY, subkey.put());
        if (sub_rc != ERROR_SUCCESS) {
            continue;
        }

        // Skip drivers that explicitly advertise CAN == 0 (raw CAN is required for VW TP2.0).
        const auto can_flag = query_reg_dword(subkey.get(), L"CAN");
        if (can_flag.has_value() && *can_flag == 0U) {
            continue;
        }

        const auto dll_wide = query_reg_string(subkey.get(), L"FunctionLibrary");
        if (!dll_wide.has_value()) {
            continue;
        }
        const std::string dll_utf8 = wide_to_utf8(*dll_wide);
        if (!driver_dll_exists(dll_utf8)) {
            continue;
        }

        const auto display_wide = query_reg_string(subkey.get(), L"Name");
        std::string display_utf8 =
            display_wide.has_value() ? wide_to_utf8(*display_wide) : wide_to_utf8(subkey_name);
        if (display_utf8.empty()) {
            display_utf8 = dll_utf8;
        }

        found.push_back(J2534Driver{std::move(display_utf8), std::move(dll_utf8)});
    }

    return sort_j2534_drivers(std::move(found));
}

} // namespace med9
