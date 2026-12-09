#include "capture.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>

namespace med9 {
namespace {

constexpr std::uint64_t kCaptureCapBytes = 64ULL * 1024ULL * 1024ULL;

struct CaptureSink {
    std::filesystem::path path;
    std::ofstream file;
    std::uint64_t bytes = 0;
};

std::filesystem::path resolve_capture_path() {
    const DWORD needed = GetEnvironmentVariableW(L"MED9_CAPTURE_PATH", nullptr, 0);
    if (needed > 1U) {
        std::wstring buf(static_cast<std::size_t>(needed), L'\0');
        const DWORD written = GetEnvironmentVariableW(L"MED9_CAPTURE_PATH", buf.data(), needed);
        if (written > 0U && written < needed) {
            buf.resize(static_cast<std::size_t>(written));
            return std::filesystem::path{buf};
        }
    }
    std::error_code ec;
    const auto temp_dir = std::filesystem::temp_directory_path(ec);
    if (!ec && !temp_dir.empty()) {
        return temp_dir / L"med9_first_contact.log";
    }
    return std::filesystem::path{L"med9_first_contact.log"};
}

} // namespace

double capture_now_sec() noexcept {
    static const auto kStart = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::steady_clock::now() - kStart;
    return std::chrono::duration<double>(elapsed).count();
}

void capture_line(std::string_view line) noexcept {
    try {
        static std::mutex sink_mutex;
        static std::optional<CaptureSink> sink;

        const std::filesystem::path target_path = resolve_capture_path();

        std::lock_guard<std::mutex> lock(sink_mutex);
        if (!sink.has_value() || sink->path != target_path || !sink->file.is_open() || !sink->file.good()) {
            sink.reset();
            std::ofstream file(target_path, std::ios::binary | std::ios::app);
            if (!file.is_open()) {
                return; // Best-effort: logging failure must never disrupt a session.
            }
            std::error_code ec;
            const auto existing_size = std::filesystem::file_size(target_path, ec);
            const std::uint64_t bytes = ec ? 0ULL : static_cast<std::uint64_t>(existing_size);
            sink.emplace(CaptureSink{target_path, std::move(file), bytes});
        }

        if (sink->bytes > kCaptureCapBytes) {
            return;
        }

        char prefix[32] = {};
        const int prefix_len = std::snprintf(prefix, sizeof(prefix), "[%8.3f] ", capture_now_sec());
        if (prefix_len <= 0 || static_cast<std::size_t>(prefix_len) >= sizeof(prefix)) {
            return;
        }

        std::string text;
        const auto plen = static_cast<std::size_t>(prefix_len);
        text.reserve(plen + line.size() + 1U);
        text.append(prefix, plen);
        text.append(line.data(), line.size());
        text.push_back('\n');

        sink->file.write(text.data(), static_cast<std::streamsize>(text.size()));
        sink->file.flush();
        if (sink->file.good()) {
            sink->bytes += static_cast<std::uint64_t>(text.size());
        } else {
            sink.reset();
        }
    } catch (...) {
        // Best-effort sink: never throw out of capture_line.
    }
}

} // namespace med9
