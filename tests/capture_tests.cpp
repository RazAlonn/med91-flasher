#include "capture.hpp"
#include "link/private/os_env.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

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
#ifdef _WIN32
        char* raw = nullptr;
        std::size_t len = 0;
        if (_dupenv_s(&raw, &len, name.c_str()) == 0 && raw != nullptr) {
            had_old = true;
            old_value = raw;
            std::free(raw);
        }
#else
        if (const char* raw = std::getenv(name.c_str()); raw != nullptr) {
            had_old = true;
            old_value = raw;
        }
#endif
    }

    ~EnvGuard() {
#ifdef _WIN32
        if (had_old) {
            (void)_putenv_s(name.c_str(), old_value.c_str());
        } else {
            (void)_putenv_s(name.c_str(), "");
        }
#else
        if (had_old) {
            (void)setenv(name.c_str(), old_value.c_str(), 1);
        } else {
            (void)unsetenv(name.c_str());
        }
#endif
    }

    void set(const std::string& val) const {
#ifdef _WIN32
        (void)_putenv_s(name.c_str(), val.c_str());
#else
        if (val.empty()) {
            (void)unsetenv(name.c_str());
        } else {
            (void)setenv(name.c_str(), val.c_str(), 1);
        }
#endif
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

#ifdef _WIN32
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

TEST_CASE("get_env retries when a Windows environment variable grows concurrently") {
    const std::string var_name = "MED9_TEST_CONCURRENT_ENV_GROWTH";
    EnvGuard guard(var_name);

    const std::wstring wname(var_name.begin(), var_name.end());
    const std::wstring wshort = L"short_val";
    const std::wstring wlong(200U, L'L');
    const std::string expected_short = "short_val";
    const std::string expected_long(200U, 'L');
    REQUIRE(SetEnvironmentVariableW(wname.c_str(), wshort.c_str()) != 0);

    std::atomic<bool> stop{false};
    std::thread writer([&]() {
        bool use_long = false;
        while (!stop.load(std::memory_order_relaxed)) {
            const std::wstring& val = use_long ? wlong : wshort;
            (void)SetEnvironmentVariableW(wname.c_str(), val.c_str());
            use_long = !use_long;
        }
    });

    int missing_count = 0;
    for (int i = 0; i < 10000; ++i) {
        const auto got = med9::link_private::get_env(var_name.c_str());
        if (!got.has_value() || (*got != expected_short && *got != expected_long)) {
            ++missing_count;
            break;
        }
    }

    stop.store(true, std::memory_order_relaxed);
    writer.join();
    (void)SetEnvironmentVariableW(wname.c_str(), nullptr);

    CHECK(missing_count == 0);
}
#endif
