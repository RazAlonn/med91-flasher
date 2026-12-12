#include "private/os_env.hpp"

#include <cstddef>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cstdlib>
#endif

namespace med9::link_private {

#ifdef _WIN32
namespace {

std::wstring ascii_to_wide(const char* name) {
    std::wstring out;
    if (name == nullptr) {
        return out;
    }
    for (const char* p = name; *p != '\0'; ++p) {
        out.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
    }
    return out;
}

} // namespace

std::optional<std::string> get_env(const char* name) {
    if (name == nullptr || *name == '\0') {
        return std::nullopt;
    }
    const std::wstring wname = ascii_to_wide(name);

    std::wstring wbuf;
    DWORD needed = GetEnvironmentVariableW(wname.c_str(), nullptr, 0U);
    constexpr int kMaxAttempts = 4;
    bool ok = false;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (needed <= 1U) {
            return std::nullopt;
        }
        wbuf.resize(static_cast<std::size_t>(needed));
        const DWORD written = GetEnvironmentVariableW(wname.c_str(), wbuf.data(), needed);
        if (written == 0U) {
            return std::nullopt;
        }
        if (written < needed) {
            wbuf.resize(static_cast<std::size_t>(written));
            ok = true;
            break;
        }
        // Environment variable grew concurrently; written is the new required buffer size.
        needed = written;
    }
    if (!ok) {
        return std::nullopt;
    }

    const int utf8_len = WideCharToMultiByte(
        CP_UTF8, 0U, wbuf.data(), static_cast<int>(wbuf.size()), nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 0) {
        return std::nullopt;
    }

    std::string utf8(static_cast<std::size_t>(utf8_len), '\0');
    const int converted = WideCharToMultiByte(
        CP_UTF8,
        0U,
        wbuf.data(),
        static_cast<int>(wbuf.size()),
        utf8.data(),
        utf8_len,
        nullptr,
        nullptr);
    if (converted <= 0) {
        return std::nullopt;
    }
    return utf8;
}

bool env_var_is_set(const char* name) noexcept {
    if (name == nullptr || *name == '\0') {
        return false;
    }
    try {
        const std::wstring wname = ascii_to_wide(name);
        return GetEnvironmentVariableW(wname.c_str(), nullptr, 0U) > 1U;
    } catch (...) {
        return false;
    }
}
#else
std::optional<std::string> get_env(const char* name) {
    if (name == nullptr || *name == '\0') {
        return std::nullopt;
    }
    const char* val = std::getenv(name);
    if (val == nullptr || *val == '\0') {
        return std::nullopt;
    }
    return std::string{val};
}

bool env_var_is_set(const char* name) noexcept {
    if (name == nullptr || *name == '\0') {
        return false;
    }
    const char* val = std::getenv(name);
    return val != nullptr && *val != '\0';
}
#endif

} // namespace med9::link_private
