#include "capture.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

namespace {

struct EnvGuard {
    std::string name;
    bool had_old = false;
    std::string old_value;

    explicit EnvGuard(std::string var_name) : name(std::move(var_name)) {
        char* raw = nullptr;
        std::size_t len = 0;
        if (_dupenv_s(&raw, &len, name.c_str()) == 0 && raw != nullptr) {
            had_old = true;
            old_value = raw;
            std::free(raw);
        }
    }

    ~EnvGuard() {
        if (had_old) {
            (void)_putenv_s(name.c_str(), old_value.c_str());
        } else {
            (void)_putenv_s(name.c_str(), "");
        }
    }

    void set(const std::string& val) const {
        (void)_putenv_s(name.c_str(), val.c_str());
    }
};

std::string read_all_text(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("capture_now_sec is monotonic and non-negative") {
    const double t0 = med9::capture_now_sec();
    const double t1 = med9::capture_now_sec();
    CHECK(t0 >= 0.0);
    CHECK(t1 >= t0);
}

TEST_CASE("capture_line appends timestamped lines to MED9_CAPTURE_PATH and switches on path change") {
    EnvGuard guard("MED9_CAPTURE_PATH");

    const auto tmp = std::filesystem::temp_directory_path();
    const auto p1 = tmp / "med9_test_capture_a.log";
    const auto p2 = tmp / "med9_test_capture_b.log";
    std::error_code ec;
    std::filesystem::remove(p1, ec);
    std::filesystem::remove(p2, ec);

    guard.set(p1.string());
    med9::capture_line("first event");
    med9::capture_line("second event");

    const std::string content1 = read_all_text(p1);
    CHECK(content1.find("] first event\n") != std::string::npos);
    CHECK(content1.find("] second event\n") != std::string::npos);
    CHECK(content1.front() == '[');

    // Switching MED9_CAPTURE_PATH reopens the new target file without losing lines.
    guard.set(p2.string());
    med9::capture_line("switched file");

    const std::string content2 = read_all_text(p2);
    CHECK(content2.find("] switched file\n") != std::string::npos);
    CHECK(content2.find("first event") == std::string::npos);

    // Switching to an unopenable path releases p2's handle and must fail silently (best-effort).
    guard.set((tmp / "med9_nonexistent_subdir_for_test" / "none.log").string());
    med9::capture_line("ignored best-effort line");
    std::filesystem::remove(p1, ec);
    std::filesystem::remove(p2, ec);
}

TEST_CASE("capture_line recovers after a broken pipe flush error without wedging") {
    EnvGuard guard("MED9_CAPTURE_PATH");

    const DWORD pid = GetCurrentProcessId();
    const std::string pipe_narrow = R"(\\.\pipe\med9_capture_recovery_)" + std::to_string(pid);
    const std::wstring pipe_wide(pipe_narrow.begin(), pipe_narrow.end());

    HANDLE h1 = CreateNamedPipeW(
        pipe_wide.c_str(),
        PIPE_ACCESS_INBOUND,
        PIPE_TYPE_BYTE | PIPE_WAIT,
        PIPE_UNLIMITED_INSTANCES,
        4096U,
        4096U,
        0U,
        nullptr);
    REQUIRE(h1 != INVALID_HANDLE_VALUE);

    std::atomic<bool> h1_closed{false};
    std::atomic<bool> h2_done{false};
    std::string received1;
    std::string received2;

    auto read_until_newline = [](HANDLE pipe) -> std::string {
        std::string out;
        char buf[256] = {};
        while (out.find('\n') == std::string::npos) {
            DWORD got = 0U;
            if (!ReadFile(pipe, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr) || got == 0U) {
                break;
            }
            out.append(buf, static_cast<std::size_t>(got));
        }
        return out;
    };

    std::thread server([&]() {
        const BOOL c1 = ConnectNamedPipe(h1, nullptr);
        if (c1 != 0 || GetLastError() == ERROR_PIPE_CONNECTED) {
            received1 = read_until_newline(h1);
        }

        HANDLE h2 = CreateNamedPipeW(
            pipe_wide.c_str(),
            PIPE_ACCESS_INBOUND,
            PIPE_TYPE_BYTE | PIPE_WAIT,
            PIPE_UNLIMITED_INSTANCES,
            4096U,
            4096U,
            0U,
            nullptr);

        (void)DisconnectNamedPipe(h1);
        (void)CloseHandle(h1);
        h1_closed.store(true);

        if (h2 != INVALID_HANDLE_VALUE) {
            const BOOL c2 = ConnectNamedPipe(h2, nullptr);
            if (c2 != 0 || GetLastError() == ERROR_PIPE_CONNECTED) {
                received2 = read_until_newline(h2);
            }
            (void)DisconnectNamedPipe(h2);
            (void)CloseHandle(h2);
        }
        h2_done.store(true);
    });

    guard.set(pipe_narrow);
    med9::capture_line("before_break");

    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!h1_closed.load() && std::chrono::steady_clock::now() < wait_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(h1_closed.load());

    // Writes to the disconnected pipe handle: flush fails and sink must reset rather than wedge.
    med9::capture_line("during_break");

    // Reopens the same pipe path and connects to h2 cleanly.
    med9::capture_line("after_recovery");

    // Switch away so capture_line releases its pipe handle cleanly.
    const auto fallback = std::filesystem::temp_directory_path() / "med9_test_capture_cleanup.log";
    guard.set(fallback.string());
    med9::capture_line("cleanup");

    // Safety unblock in case a regression prevented capture_line from reconnecting to h2.
    if (!h2_done.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!h2_done.load()) {
            HANDLE unblock = CreateFileW(
                pipe_wide.c_str(), GENERIC_WRITE, 0U, nullptr, OPEN_EXISTING, 0U, nullptr);
            if (unblock != INVALID_HANDLE_VALUE) {
                (void)CloseHandle(unblock);
            }
        }
    }

    server.join();
    std::error_code ec;
    std::filesystem::remove(fallback, ec);

    CHECK(received1.find("] before_break\n") != std::string::npos);
    CHECK(received2.find("] after_recovery\n") != std::string::npos);
}
