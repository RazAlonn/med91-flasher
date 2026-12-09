#include "catalog.hpp"
#include "engine.hpp"
#include "link/private/openport_test_hooks.hpp"
#include "protocol.hpp"
#include "sim/firmware_ecu.hpp"
#include "sim/frame_tap.hpp"
#include "sim/virtual_clock.hpp"
#include "transport.hpp"
#include "ui/ui_format.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace std::chrono_literals;

const std::filesystem::path kDataDir{MED9_SOURCE_DIR "/data"};

struct TempFile {
    std::filesystem::path path;

    explicit TempFile(std::string filename)
        : path(std::filesystem::temp_directory_path() / filename) {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    ~TempFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
};

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const std::u8string& dirname_utf8)
        : path(std::filesystem::temp_directory_path() / std::filesystem::path(dirname_utf8)) {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
        REQUIRE(!ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

std::string path_to_utf8_str(const std::filesystem::path& p) {
    const std::u8string u8 = p.u8string();
    std::string out;
    out.reserve(u8.size());
    for (const char8_t ch : u8) {
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

class SilentJ2534Port final : public med9::link_private::J2534Port {
public:
    explicit SilentJ2534Port(std::shared_ptr<std::atomic<std::uint32_t>> tx_count)
        : tx_count_(std::move(tx_count)) {}

    med9::Done write_can(
        std::uint32_t /*can_id*/,
        std::span<const std::uint8_t> /*data*/,
        std::uint32_t /*timeout_ms*/) override {
        tx_count_->fetch_add(1U, std::memory_order_release);
        return med9::ok();
    }

    med9::Result<std::optional<med9::link_private::CanFrame>> read_can(std::uint32_t timeout_ms) override {
        if (timeout_ms > 0U) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min<std::uint32_t>(timeout_ms, 5U)));
        }
        return std::optional<med9::link_private::CanFrame>{std::nullopt};
    }

    med9::Result<std::optional<med9::link_private::RawCanFrame>> read_raw(std::uint32_t /*timeout_ms*/) override {
        return std::optional<med9::link_private::RawCanFrame>{std::nullopt};
    }

    med9::Result<std::uint32_t> read_vbatt() override {
        return 12400U;
    }

    void close() noexcept override {}

private:
    std::shared_ptr<std::atomic<std::uint32_t>> tx_count_;
};

void write_bytes_file(const std::filesystem::path& path, std::span<const std::uint8_t> data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out.is_open());
    std::string raw;
    raw.reserve(data.size());
    for (const std::uint8_t b : data) {
        raw.push_back(static_cast<char>(b));
    }
    out.write(raw.data(), static_cast<std::streamsize>(raw.size()));
    REQUIRE(out.good());
}

std::string read_text_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.is_open());
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

template <class Pred>
bool wait_until(med9::Engine& engine, Pred&& pred, std::chrono::milliseconds timeout = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred(engine.snapshot())) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return pred(engine.snapshot());
}

std::uint32_t length_prefixed_stream_crc32(const std::vector<med9::Bytes>& frames) {
    med9::Bytes stream;
    for (const auto& f : frames) {
        med9::proto::append_be16(stream, static_cast<std::uint16_t>(f.size()));
        stream.insert(stream.end(), f.begin(), f.end());
    }
    return med9::proto::crc32(stream);
}

// Decorator recording thread affinity, READ_VBATT count, optional KWP send hook, and close count.
struct TransportProbe {
    mutable std::mutex mutex;
    std::set<std::thread::id> tids;
    std::atomic<std::uint32_t> voltage_reads{0U};
    std::atomic<std::uint32_t> close_calls{0U};
    std::atomic<std::uint32_t> construct_calls{0U};
    std::atomic<std::uint32_t> channel_setup_calls{0U};
    std::function<void()> on_read_voltage;
    std::function<med9::Result<med9::ChannelInfo>(std::function<med9::Result<med9::ChannelInfo>()>)>
        intercept_channel_setup;
    std::function<void(std::span<const std::uint8_t>)> on_send;
    std::function<med9::Bytes(std::span<const std::uint8_t>, std::function<med9::Bytes(std::span<const std::uint8_t>)>)>
        intercept_send;

    void record_tid() {
        const std::lock_guard<std::mutex> lock(mutex);
        tids.insert(std::this_thread::get_id());
    }
};

class ProbingTransport final : public med9::Transport {
public:
    ProbingTransport(med9::Transport& inner, std::shared_ptr<TransportProbe> probe)
        : inner_(inner),
          probe_(std::move(probe)) {
        probe_->construct_calls.fetch_add(1U, std::memory_order_relaxed);
        probe_->record_tid();
    }

    med9::Result<med9::ChannelInfo> channel_setup() override {
        probe_->record_tid();
        probe_->channel_setup_calls.fetch_add(1U, std::memory_order_relaxed);
        if (probe_->intercept_channel_setup) {
            return probe_->intercept_channel_setup([this]() { return inner_.channel_setup(); });
        }
        return inner_.channel_setup();
    }

    med9::Bytes send(std::span<const std::uint8_t> kwp_msg) override {
        probe_->record_tid();
        if (probe_->on_send) {
            probe_->on_send(kwp_msg);
        }
        if (probe_->intercept_send) {
            return probe_->intercept_send(
                kwp_msg,
                [this](std::span<const std::uint8_t> m) { return inner_.send(m); });
        }
        return inner_.send(kwp_msg);
    }

    med9::Bytes recv() override {
        probe_->record_tid();
        return inner_.recv();
    }

    void keep_alive() override {
        probe_->record_tid();
        inner_.keep_alive();
    }

    void set_fast_poll(bool on) override {
        probe_->record_tid();
        inner_.set_fast_poll(on);
    }

    void set_abort_flag(const std::atomic<bool>* flag) noexcept override {
        inner_.set_abort_flag(flag);
    }

    med9::VoltageReading read_voltage() override {
        probe_->record_tid();
        probe_->voltage_reads.fetch_add(1U, std::memory_order_relaxed);
        if (probe_->on_read_voltage) {
            probe_->on_read_voltage();
        }
        return inner_.read_voltage();
    }

    void close() noexcept override {
        probe_->record_tid();
        probe_->close_calls.fetch_add(1U, std::memory_order_relaxed);
        inner_.close();
    }

private:
    med9::Transport& inner_;
    std::shared_ptr<TransportProbe> probe_;
};

med9::EngineConfig make_test_config() {
    med9::EngineConfig cfg;
    cfg.data_dir = kDataDir.string();
    cfg.driver_dll_path = "mock_op20pt32.dll";
    return cfg;
}

} // namespace

TEST_CASE("Engine prepare_cal validates image, stages single-use tickets, and CancelFlash returns to Idle") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    auto probe = std::make_shared<TransportProbe>();

    med9::Engine engine(
        make_test_config(),
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    // 1. Missing file rejected.
    const auto missing = engine.prepare_cal("definitely_missing_med9_file.bin");
    CHECK(!missing.ok);
    CHECK(missing.ticket_id == 0U);
    CHECK(!missing.reject_reason.empty());
    CHECK(engine.snapshot().activity == med9::Activity::Idle);

    // 2. Wrong-size file rejected.
    TempFile wrong_size("med9_engine_wrong_size.bin");
    const std::vector<std::uint8_t> small_bytes(1024U, 0xFFU);
    write_bytes_file(wrong_size.path, small_bytes);
    const auto bad_sz = engine.prepare_cal(wrong_size.path.string());
    CHECK(!bad_sz.ok);
    CHECK(bad_sz.reject_reason.find("2 MB") != std::string::npos);
    CHECK(engine.snapshot().activity == med9::Activity::Idle);

    // 3. Valid 2 MB file with stale checksum + non-blank cal boot area + second-sector edit.
    TempFile valid_file("med9_engine_valid_cal.bin");
    med9::Bytes bin = med9::test::make_valid_bin_with_pn("1K8907115F");
    bin.at(0x1C0000U) ^= 0x01U;  // stale BE16 checksum -> auto-fixed
    bin.at(0x1C0100U) = 0x55U;   // non-blank cal boot descriptor -> advisory
    bin.at(0x1F0010U) = 0xAAU;   // second sector edit -> advisory
    write_bytes_file(valid_file.path, bin);

    const auto ok_check = engine.prepare_cal(valid_file.path.string());
    REQUIRE(ok_check.ok);
    CHECK(ok_check.ticket_id >= 1U);
    CHECK(ok_check.checksums_fixed >= 1U);
    CHECK(ok_check.advisories.size() >= 2U);

    // PreparingFlash pauses Write/Identify/Driver/Abort gates (Abort is ONLY armed during Writing).
    const auto prep_snap = engine.snapshot();
    CHECK(prep_snap.activity == med9::Activity::PreparingFlash);
    CHECK(!prep_snap.gates.can_write);
    CHECK(!prep_snap.gates.can_identify);
    CHECK(!prep_snap.gates.can_measure);
    CHECK(!prep_snap.gates.can_faults);
    CHECK(!prep_snap.gates.can_abort);
    CHECK(!prep_snap.gates.can_change_driver);

    // Cancel returns to Idle and invalidates the ticket.
    engine.post(med9::CmdCancelFlash{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle;
    }));

    // Reusing the cancelled ticket fails without touching the ECU.
    engine.post(med9::CmdFlashCal{ok_check.ticket_id, "FLASH"});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.last_flash_verdict == med9::FlashVerdict::Failed;
    }));
    CHECK(ecu->channel_setup_calls == 0U);

    // Bad confirm token refuses and consumes the ticket without touching the ECU.
    const auto second_check = engine.prepare_cal(valid_file.path.string());
    REQUIRE(second_check.ok);
    CHECK(second_check.ticket_id > ok_check.ticket_id);
    engine.post(med9::CmdFlashCal{second_check.ticket_id, "NOT_FLASH"});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle &&
               s.last_flash_verdict == med9::FlashVerdict::Failed;
    }));
    CHECK(ecu->channel_setup_calls == 0U);
    CHECK(ecu->erased_regions.empty());
}

TEST_CASE("Engine runs full 851-frame / 0xE9F410E9 cal flash on one worker thread") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    ecu->voltage_mv = 12600U;
    auto tap = std::make_shared<med9::test::FrameTap>(*ecu);
    auto probe = std::make_shared<TransportProbe>();

    TempFile valid_file("med9_engine_wire_pin.bin");
    const med9::Bytes bin = med9::test::make_valid_bin();
    write_bytes_file(valid_file.path, bin);

    const std::thread::id main_tid = std::this_thread::get_id();
    {
        med9::Engine engine(
            make_test_config(),
            [tap, probe]() -> std::unique_ptr<med9::Transport> {
                return std::make_unique<ProbingTransport>(*tap, probe);
            },
            []() -> std::unique_ptr<med9::Clock> {
                return std::make_unique<med9::test::VirtualClock>();
            });

        const auto check = engine.prepare_cal(valid_file.path.string());
        REQUIRE(check.ok);
        engine.post(med9::CmdFlashCal{check.ticket_id, "FLASH"});

        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.activity == med9::Activity::Idle &&
                   s.last_flash_verdict != med9::FlashVerdict::None;
        }));

        const auto snap = engine.snapshot();
        CHECK(snap.last_flash_verdict == med9::FlashVerdict::Confirmed);
        CHECK(snap.progress == doctest::Approx(1.0));
        CHECK(snap.last_error.empty());
        CHECK(snap.status_text.find("ignition OFF") != std::string::npos);
        CHECK(snap.has_identity);
        CHECK(snap.identity.part_number == "1K0907115J");
        CHECK(snap.log.size() <= 200U);
        CHECK(!snap.log.empty());

        // Exact 851-frame / 0xE9F410E9 wire pin through Engine facade.
        CHECK(tap->sent.size() == 851U);
        CHECK(length_prefixed_stream_crc32(tap->sent) == 0xE9F410E9U);

        // Simulated key cycle boots back into application mode.
        ecu->simulate_app_boot();
        CHECK(!ecu->in_programming_engine());
    }

    // All Transport methods including close() ran exclusively on one worker thread != main thread.
    CHECK(probe->close_calls.load() >= 1U);
    const std::lock_guard<std::mutex> lock(probe->mutex);
    REQUIRE(probe->tids.size() == 1U);
    CHECK(*probe->tids.begin() != main_tid);
}

TEST_CASE("Engine reports honest unconfirmed flash verdicts and enforces voltage check") {
    TempFile valid_file("med9_engine_verdicts.bin");
    write_bytes_file(valid_file.path, med9::test::make_valid_bin());

    SUBCASE("ChecksumUnconfirmed when 31 C5 verdict is silent") {
        auto ecu = std::make_shared<med9::test::FirmwareEcu>();
        ecu->voltage_mv = 12400U;
        ecu->force_c5_silent = true;
        auto probe = std::make_shared<TransportProbe>();

        med9::Engine engine(
            make_test_config(),
            [ecu, probe]() -> std::unique_ptr<med9::Transport> {
                return std::make_unique<ProbingTransport>(*ecu, probe);
            },
            []() -> std::unique_ptr<med9::Clock> {
                return std::make_unique<med9::test::VirtualClock>();
            });

        const auto check = engine.prepare_cal(valid_file.path.string());
        REQUIRE(check.ok);
        engine.post(med9::CmdFlashCal{check.ticket_id, "FLASH"});
        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.activity == med9::Activity::Idle &&
                   s.last_flash_verdict != med9::FlashVerdict::None;
        }));
        CHECK(engine.snapshot().last_flash_verdict == med9::FlashVerdict::ChecksumUnconfirmed);
    }

    SUBCASE("FinalizeUnconfirmed when finalize repeats drop after pass 1") {
        auto ecu = std::make_shared<med9::test::FirmwareEcu>();
        ecu->voltage_mv = 12400U;
        ecu->c5_silent_after_results = 1U;
        auto probe = std::make_shared<TransportProbe>();

        med9::Engine engine(
            make_test_config(),
            [ecu, probe]() -> std::unique_ptr<med9::Transport> {
                return std::make_unique<ProbingTransport>(*ecu, probe);
            },
            []() -> std::unique_ptr<med9::Clock> {
                return std::make_unique<med9::test::VirtualClock>();
            });

        const auto check = engine.prepare_cal(valid_file.path.string());
        REQUIRE(check.ok);
        engine.post(med9::CmdFlashCal{check.ticket_id, "FLASH"});
        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.activity == med9::Activity::Idle &&
                   s.last_flash_verdict != med9::FlashVerdict::None;
        }));
        CHECK(engine.snapshot().last_flash_verdict == med9::FlashVerdict::FinalizeUnconfirmed);
    }

    SUBCASE("Zero voltage blocks flash and idle poll updates can_write gate") {
        auto ecu = std::make_shared<med9::test::FirmwareEcu>();
        ecu->voltage_mv = 0U;
        auto probe = std::make_shared<TransportProbe>();

        med9::Engine engine(
            make_test_config(),
            [ecu, probe]() -> std::unique_ptr<med9::Transport> {
                return std::make_unique<ProbingTransport>(*ecu, probe);
            },
            []() -> std::unique_ptr<med9::Clock> {
                return std::make_unique<med9::test::VirtualClock>();
            });

        // Wait for idle READ_VBATT poll to observe 0 mV.
        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.voltage.status == med9::VoltageStatus::Millivolts && s.voltage.millivolts == 0U;
        }));
        const auto zero_snap = engine.snapshot();
        CHECK(!zero_snap.gates.can_write);
        CHECK(zero_snap.gates.can_identify);

        // prepare_cal itself refuses when OBD voltage does not allow writes.
        const auto zero_check = engine.prepare_cal(valid_file.path.string());
        CHECK(!zero_check.ok);
        CHECK(!zero_check.reject_reason.empty());
        CHECK(engine.snapshot().activity == med9::Activity::Idle);

        // Switching to ReadFailed keeps can_write false and blocks prepare_cal.
        ecu->voltage_read_fails = true;
        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.voltage.status == med9::VoltageStatus::ReadFailed;
        }));
        CHECK(!engine.snapshot().gates.can_write);
        CHECK(engine.snapshot().gates.can_identify);
        CHECK(!engine.prepare_cal(valid_file.path.string()).ok);

        // Restoring voltage to 12.4 V re-enables can_write and prepare_cal.
        ecu->voltage_read_fails = false;
        ecu->voltage_mv = 12400U;
        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.voltage.status == med9::VoltageStatus::Millivolts && s.voltage.millivolts == 12400U;
        }));
        CHECK(engine.snapshot().gates.can_write);

        // If voltage drops to 0 mV after prepare_cal stages, flash refuses without erasing.
        const auto staged = engine.prepare_cal(valid_file.path.string());
        REQUIRE(staged.ok);
        ecu->voltage_mv = 0U;
        engine.post(med9::CmdFlashCal{staged.ticket_id, "FLASH"});
        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.activity == med9::Activity::Idle &&
                   s.last_flash_verdict == med9::FlashVerdict::Failed;
        }));
        CHECK(ecu->erased_regions.empty());
    }
}

TEST_CASE("Engine abort() works lock-free during Writing and does not leak to next operation") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    ecu->voltage_mv = 12500U;
    auto probe = std::make_shared<TransportProbe>();

    std::mutex gate_mtx;
    std::condition_variable gate_cv;
    bool hit_transfer = false;
    bool allow_continue = false;

    probe->on_send = [&](std::span<const std::uint8_t> msg) {
        if (!msg.empty() && msg.front() == 0x36U) {
            std::unique_lock<std::mutex> lock(gate_mtx);
            if (!hit_transfer) {
                hit_transfer = true;
                gate_cv.notify_all();
                gate_cv.wait_for(lock, 5s, [&] { return allow_continue; });
            }
        }
    };

    TempFile valid_file("med9_engine_abort.bin");
    write_bytes_file(valid_file.path, med9::test::make_valid_bin());

    med9::Engine engine(
        make_test_config(),
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    const auto check = engine.prepare_cal(valid_file.path.string());
    REQUIRE(check.ok);
    engine.post(med9::CmdFlashCal{check.ticket_id, "FLASH"});

    {
        std::unique_lock<std::mutex> lock(gate_mtx);
        REQUIRE(gate_cv.wait_for(lock, 5s, [&] { return hit_transfer; }));
    }

    const auto writing_snap = engine.snapshot();
    CHECK(writing_snap.activity == med9::Activity::Writing);
    CHECK(writing_snap.gates.can_abort);
    CHECK(!writing_snap.gates.can_write);
    CHECK(!writing_snap.gates.can_identify);

    // Lock-free abort while worker is inside active flash.
    engine.abort();
    {
        const std::lock_guard<std::mutex> lock(gate_mtx);
        allow_continue = true;
    }
    gate_cv.notify_all();

    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle &&
               s.last_flash_verdict != med9::FlashVerdict::None;
    }));
    CHECK(engine.snapshot().last_flash_verdict == med9::FlashVerdict::Aborted);

    // Abort flag must not leak into the next operation.
    engine.post(med9::CmdIdentify{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && s.last_error.empty() && s.has_identity;
    }));
    CHECK(engine.snapshot().identity.part_number == "1K0907115J");
}

TEST_CASE("Idle READ_VBATT polling pauses during PreparingFlash and Measuring") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    ecu->voltage_mv = 12300U;
    auto probe = std::make_shared<TransportProbe>();

    TempFile valid_file("med9_engine_pause_poll.bin");
    write_bytes_file(valid_file.path, med9::test::make_valid_bin());

    med9::Engine engine(
        make_test_config(),
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    // Wait for at least 2 idle voltage polls.
    REQUIRE(wait_until(engine, [&](const med9::Snapshot&) {
        return probe->voltage_reads.load() >= 2U;
    }));

    // Enter PreparingFlash -> idle READ_VBATT must pause.
    const auto check = engine.prepare_cal(valid_file.path.string());
    REQUIRE(check.ok);
    std::this_thread::sleep_for(35ms); // let any in-flight poll finish
    const std::uint32_t during_prep_start = probe->voltage_reads.load();
    std::this_thread::sleep_for(120ms);
    CHECK(probe->voltage_reads.load() == during_prep_start);

    // Cancel -> back to Idle -> polling resumes.
    engine.post(med9::CmdCancelFlash{});
    REQUIRE(wait_until(engine, [&](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && probe->voltage_reads.load() > during_prep_start;
    }));

    // Enter Measuring -> idle READ_VBATT must pause.
    engine.post(med9::CmdStartMeasuring{{1U}, false, {}, {}});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Measuring && !s.measuring_rows.empty();
    }));
    const std::uint32_t during_meas_start = probe->voltage_reads.load();
    std::this_thread::sleep_for(120ms);
    CHECK(probe->voltage_reads.load() == during_meas_start);

    engine.post(med9::CmdStopMeasuring{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle;
    }));
}

TEST_CASE("Engine Identify, ConnectSecurity, live Measuring with Fast Timing + CSV, and post-measuring wire pin") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    ecu->voltage_mv = 12500U;
    auto tap = std::make_shared<med9::test::FrameTap>(*ecu);
    auto probe = std::make_shared<TransportProbe>();

    TempFile csv_file("med9_engine_live_diag.csv");
    TempFile valid_file("med9_engine_post_meas_flash.bin");
    write_bytes_file(valid_file.path, med9::test::make_valid_bin());

    med9::Engine engine(
        make_test_config(),
        [tap, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*tap, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    // Startup populates default CDL named measurements immediately (before Identify).
    const auto initial_snap = engine.snapshot();
    CHECK(initial_snap.available_measurements.size() == 207U);

    // 1. Read-only Identify (no SA2, no 10 85).
    engine.post(med9::CmdIdentify{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && s.has_identity;
    }));
    const auto id_snap = engine.snapshot();
    CHECK(id_snap.identity.part_number == "1K0907115J");
    CHECK(id_snap.identity.vw_sw == "1K0 907 115 J");
    CHECK(id_snap.identity.flash_counter == "0 attempts, 0 successful");
    CHECK(id_snap.engine_family == "axx");
    CHECK(id_snap.available_measurements.size() == 223U);
    for (const auto& frame : tap->sent) {
        CHECK((frame.empty() || frame.front() != 0x27U));
        CHECK((frame.empty() || frame.front() != 0x10U));
    }

    // 2. Live Measuring with explicit named items + Fast Timing (0x83) + Diagnostic CSV.
    const auto find_item = [&](std::string_view name) -> med9::MeasuringItem {
        const auto it = std::find_if(
            id_snap.available_measurements.begin(),
            id_snap.available_measurements.end(),
            [&](const med9::MeasuringItem& m) { return m.name == name; });
        REQUIRE(it != id_snap.available_measurements.end());
        return *it;
    };
    med9::CmdStartMeasuring meas_cmd;
    meas_cmd.fast_timing = true;
    meas_cmd.csv_path = csv_file.path.string();
    meas_cmd.items = {
        find_item("Engine Speed (G28)"),
        find_item("Engine Load"),
    };
    engine.post(std::move(meas_cmd));
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Measuring &&
               s.fast_timing_active &&
               s.csv_rows_written >= 2U &&
               s.measuring_rows.size() == 2U &&
               !s.measuring_rows.front().value_text.empty();
    }));

    const auto meas_snap = engine.snapshot();
    CHECK(!meas_snap.gates.can_abort);
    CHECK(!meas_snap.gates.can_write);
    CHECK(!meas_snap.gates.can_change_driver);
    REQUIRE(meas_snap.measuring_rows.size() == 2U);
    CHECK(meas_snap.measuring_rows.at(0U).name == "Engine Speed (G28)");
    CHECK(meas_snap.measuring_rows.at(1U).name == "Engine Load");
    CHECK(!meas_snap.measuring_rows.at(0U).value_text.empty());
    CHECK(!meas_snap.measuring_rows.at(1U).value_text.empty());
    CHECK(meas_snap.measuring_samples >= 2U);

    engine.post(med9::CmdStopMeasuring{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle;
    }));

    // Verify CSV was flushed and contains name-only headers (no group/field numbers) for only the 2 watched items.
    const std::string csv_text = read_text_file(csv_file.path);
    CHECK(csv_text.rfind("Time (s),Engine Speed (G28)", 0U) == 0U);
    CHECK(csv_text.find("Engine Load") != std::string::npos);
    CHECK(csv_text.find("G001") == std::string::npos);
    CHECK(std::count(csv_text.begin(), csv_text.end(), '\n') >= 3);

    // 3. ConnectSecurity unlocks SA2.
    engine.post(med9::CmdConnectSecurity{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle &&
               s.status_text.find("security unlocked") != std::string::npos;
    }));

    // 4. Subsequent cal flash still emits the exact 851-frame / 0xE9F410E9 wire pin (no 0x83).
    tap->sent.clear();
    const auto check = engine.prepare_cal(valid_file.path.string());
    REQUIRE(check.ok);
    engine.post(med9::CmdFlashCal{check.ticket_id, "FLASH"});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle &&
               s.last_flash_verdict == med9::FlashVerdict::Confirmed;
    }));
    CHECK(tap->sent.size() == 851U);
    CHECK(length_prefixed_stream_crc32(tap->sent) == 0xE9F410E9U);
}

TEST_CASE("Engine Fault Codes read, Freeze Frame, and atomic Clear & Re-read (clean and reread-fail)") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    auto probe = std::make_shared<TransportProbe>();

    std::atomic<bool> faults_present{true};
    std::atomic<bool> fail_reread_after_clear{false};
    std::atomic<bool> just_cleared{false};

    probe->intercept_send =
        [&](std::span<const std::uint8_t> msg,
            std::function<med9::Bytes(std::span<const std::uint8_t>)> next) -> med9::Bytes {
        // 18 00 FF 00 -> 58 ...
        if (msg.size() == 4U && msg[0] == 0x18U && msg[1] == 0x00U && msg[2] == 0xFFU && msg[3] == 0x00U) {
            if (just_cleared.exchange(false) && fail_reread_after_clear.load()) {
                return {}; // simulate channel drop on post-clear re-read
            }
            if (faults_present.load()) {
                // One fault: 0x3019 (P3019 / VAG 12313), status 0x64
                return {0x58U, 0x01U, 0x30U, 0x19U, 0x64U};
            }
            return {0x58U, 0x01U, 0xFFU, 0xFFU, 0x88U}; // healthy no-faults sentinel
        }
        // 12 00 04 30 19 -> real P3019 freeze frame
        if (msg.size() == 5U && msg[0] == 0x12U && msg[1] == 0x00U && msg[2] == 0x04U &&
            msg[3] == 0x30U && msg[4] == 0x19U) {
            return med9::Bytes(med9::test::kFreezeFrameP3019.begin(), med9::test::kFreezeFrameP3019.end());
        }
        // 14 FF 00 -> 54
        if (msg.size() == 3U && msg[0] == 0x14U && msg[1] == 0xFFU && msg[2] == 0x00U) {
            faults_present.store(false);
            just_cleared.store(true);
            return {0x54U};
        }
        return next(msg);
    };

    med9::Engine engine(
        make_test_config(),
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    // 1. Read faults -> P3019 enriched from data/fault_codes.json.
    engine.post(med9::CmdReadFaults{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && !s.faults.empty();
    }));
    const auto f_snap = engine.snapshot();
    REQUIRE(f_snap.faults.size() == 1U);
    CHECK(f_snap.faults.at(0U).code == 0x3019U);
    CHECK(f_snap.faults.at(0U).sae_code == "P3019");
    CHECK(f_snap.faults.at(0U).vag_code == "12313");
    CHECK(f_snap.faults.at(0U).status_bits == "01100100");
    CHECK(!f_snap.faults.at(0U).description.empty());
    CHECK(f_snap.faults_reread_ok);

    // 2. Read freeze frame (defaulting to first fault when dtc_code == 0).
    engine.post(med9::CmdReadFreezeFrame{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && s.freeze_frame.available;
    }));
    const auto ff_snap = engine.snapshot();
    CHECK(ff_snap.freeze_frame.dtc_code == 0x3019U);
    CHECK(ff_snap.freeze_frame.lines.size() >= 6U);

    // 3. Clear faults + failed re-read -> faults_reread_ok == false (never shown clean).
    fail_reread_after_clear.store(true);
    engine.post(med9::CmdClearFaults{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && !s.faults_reread_ok;
    }));
    const auto bad_reread = engine.snapshot();
    CHECK(!bad_reread.faults_reread_ok);
    CHECK(!bad_reread.last_error.empty());
    CHECK(bad_reread.faults.empty());

    // 4. Clear faults + healthy re-read -> faults_reread_ok == true, 0 faults remaining.
    faults_present.store(true);
    fail_reread_after_clear.store(false);
    engine.post(med9::CmdClearFaults{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && s.faults_reread_ok && s.last_error.empty();
    }));
    CHECK(engine.snapshot().faults.empty());
}

TEST_CASE("Engine SelectDriver rebuilds transport on worker thread and log is capped at 200 lines") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    auto probe = std::make_shared<TransportProbe>();

    med9::Engine engine(
        make_test_config(),
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    // Wait for initial transport creation.
    REQUIRE(wait_until(engine, [&](const med9::Snapshot&) {
        return probe->construct_calls.load() >= 1U;
    }));

    // Post > 210 driver switches to verify transport rebuild and 200-entry log ring cap.
    for (int i = 0; i < 210; ++i) {
        engine.post(med9::CmdSelectDriver{"mock_driver_" + std::to_string(i) + ".dll"});
    }
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.selected_driver_dll == "mock_driver_209.dll";
    }));

    const auto snap = engine.snapshot();
    CHECK(snap.log.size() == 200U);
    CHECK(probe->close_calls.load() >= 1U);
    // LogEntry::seq stays strictly monotonic across 200-entry ring rollovers.
    REQUIRE(!snap.log.empty());
    CHECK(snap.log.front().seq > 1U);
    for (std::size_t i = 1U; i < snap.log.size(); ++i) {
        CHECK(snap.log[i].seq == snap.log[i - 1U].seq + 1U);
    }
}

TEST_CASE("Engine abort() before queued CmdFlashCal is never wiped by subsequent post()") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    ecu->voltage_mv = 12500U;
    auto probe = std::make_shared<TransportProbe>();

    std::mutex gate_mtx;
    std::condition_variable gate_cv;
    bool in_voltage_poll = false;
    bool allow_voltage_return = false;

    probe->on_read_voltage = [&]() {
        std::unique_lock<std::mutex> lock(gate_mtx);
        if (!in_voltage_poll) {
            in_voltage_poll = true;
            gate_cv.notify_all();
            gate_cv.wait_for(lock, 5s, [&] { return allow_voltage_return; });
        }
    };

    TempFile valid_file("med9_engine_abort_queued_flash.bin");
    write_bytes_file(valid_file.path, med9::test::make_valid_bin());

    med9::Engine engine(
        make_test_config(),
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    {
        std::unique_lock<std::mutex> lock(gate_mtx);
        REQUIRE(gate_cv.wait_for(lock, 5s, [&] { return in_voltage_poll; }));
    }

    const auto check = engine.prepare_cal(valid_file.path.string());
    REQUIRE(check.ok);
    engine.post(med9::CmdFlashCal{check.ticket_id, "FLASH"});
    engine.abort();
    engine.post(med9::CmdIdentify{});

    {
        const std::lock_guard<std::mutex> lock(gate_mtx);
        allow_voltage_return = true;
    }
    gate_cv.notify_all();

    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && s.has_identity;
    }));
    CHECK(ecu->erased_regions.empty());
    CHECK(engine.snapshot().last_error.empty());
    CHECK(engine.snapshot().last_flash_verdict == med9::FlashVerdict::None);
}

TEST_CASE("Engine abort() lifecycle: no sticky leak after Writing, no wipe during Measuring, can_abort gated") {
    SUBCASE("Queued CmdReadFaults after aborted Writing succeeds and can_abort disables while unwinding") {
        auto ecu = std::make_shared<med9::test::FirmwareEcu>();
        ecu->voltage_mv = 12500U;
        auto probe = std::make_shared<TransportProbe>();

        std::mutex gate_mtx;
        std::condition_variable gate_cv;
        bool hit_transfer = false;
        bool allow_continue = false;

        probe->on_send = [&](std::span<const std::uint8_t> msg) {
            if (!msg.empty() && msg.front() == 0x36U) {
                std::unique_lock<std::mutex> lock(gate_mtx);
                if (!hit_transfer) {
                    hit_transfer = true;
                    gate_cv.notify_all();
                    gate_cv.wait_for(lock, 5s, [&] { return allow_continue; });
                }
            }
        };
        probe->intercept_send =
            [&](std::span<const std::uint8_t> msg,
                std::function<med9::Bytes(std::span<const std::uint8_t>)> next) -> med9::Bytes {
            if (msg.size() == 4U && msg[0] == 0x18U && msg[1] == 0x00U &&
                msg[2] == 0xFFU && msg[3] == 0x00U) {
                return {0x58U, 0x01U, 0xFFU, 0xFFU, 0x88U};
            }
            return next(msg);
        };

        TempFile valid_file("med9_engine_abort_sticky.bin");
        write_bytes_file(valid_file.path, med9::test::make_valid_bin());

        med9::Engine engine(
            make_test_config(),
            [ecu, probe]() -> std::unique_ptr<med9::Transport> {
                return std::make_unique<ProbingTransport>(*ecu, probe);
            },
            []() -> std::unique_ptr<med9::Clock> {
                return std::make_unique<med9::test::VirtualClock>();
            });

        CHECK(!engine.snapshot().has_read_faults);

        const auto check = engine.prepare_cal(valid_file.path.string());
        REQUIRE(check.ok);
        engine.post(med9::CmdFlashCal{check.ticket_id, "FLASH"});
        {
            std::unique_lock<std::mutex> lock(gate_mtx);
            REQUIRE(gate_cv.wait_for(lock, 5s, [&] { return hit_transfer; }));
        }

        CHECK(engine.snapshot().gates.can_abort);
        engine.abort();
        const auto unwinding_snap = engine.snapshot();
        CHECK(unwinding_snap.abort_pending);
        CHECK(!unwinding_snap.gates.can_abort);

        // Queue a new operation while Writing is still unwinding.
        engine.post(med9::CmdReadFaults{});
        {
            const std::lock_guard<std::mutex> lock(gate_mtx);
            allow_continue = true;
        }
        gate_cv.notify_all();

        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.activity == med9::Activity::Idle && s.has_read_faults;
        }));
        const auto done_snap = engine.snapshot();
        CHECK(done_snap.last_error.empty());
        CHECK(done_snap.faults.empty());
        CHECK(!done_snap.abort_pending);
    }

    SUBCASE("post(CmdIdentify) after abort() during Measuring does not wipe abort") {
        auto ecu = std::make_shared<med9::test::FirmwareEcu>();
        ecu->voltage_mv = 12500U;
        auto probe = std::make_shared<TransportProbe>();

        med9::Engine engine(
            make_test_config(),
            [ecu, probe]() -> std::unique_ptr<med9::Transport> {
                return std::make_unique<ProbingTransport>(*ecu, probe);
            },
            []() -> std::unique_ptr<med9::Clock> {
                return std::make_unique<med9::test::VirtualClock>();
            });

        engine.post(med9::CmdStartMeasuring{{1U}, false, {}, {}});
        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.activity == med9::Activity::Measuring && s.measuring_samples >= 2U;
        }));

        engine.abort();
        engine.post(med9::CmdIdentify{});

        REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
            return s.activity == med9::Activity::Idle && s.has_identity;
        }));
        CHECK(engine.snapshot().last_error.empty());
        CHECK(engine.snapshot().identity.part_number == "1K0907115J");
    }
}

TEST_CASE("Engine abort() and destructor interrupt unresponsive OpenPortTp20 channel_setup promptly") {
    auto tx_count = std::make_shared<std::atomic<std::uint32_t>>(0U);
    auto wall_start = std::chrono::steady_clock::now();

    {
        med9::Engine engine(
            make_test_config(),
            [tx_count]() -> std::unique_ptr<med9::Transport> {
                auto port = std::make_unique<SilentJ2534Port>(tx_count);
                return med9::link_private::OpenPortTestAccess::create_with_port(
                    med9::OpenPortTp20::kDefaultEcuDest, std::move(port));
            },
            med9::ClockFactory{});

        engine.post(med9::CmdReadFaults{});
        const auto wait_deadline = std::chrono::steady_clock::now() + 3s;
        while (tx_count->load(std::memory_order_acquire) == 0U &&
               std::chrono::steady_clock::now() < wait_deadline) {
            std::this_thread::sleep_for(5ms);
        }
        REQUIRE(tx_count->load(std::memory_order_acquire) >= 1U);

        wall_start = std::chrono::steady_clock::now();
        engine.abort();
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - wall_start)
                                .count();
    CHECK(elapsed_ms < 1000);
}

TEST_CASE("Engine exits Measuring cleanly on fatal DeviceOpen without spinning and updates csv_recording_active") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    auto probe = std::make_shared<TransportProbe>();
    std::atomic<bool> fail_device{false};

    probe->intercept_send =
        [&](std::span<const std::uint8_t> msg,
            std::function<med9::Bytes(std::span<const std::uint8_t>)> next) -> med9::Bytes {
        if (fail_device.load(std::memory_order_acquire)) {
            return {};
        }
        return next(msg);
    };
    probe->intercept_channel_setup =
        [&](std::function<med9::Result<med9::ChannelInfo>()> next) -> med9::Result<med9::ChannelInfo> {
        if (fail_device.load(std::memory_order_acquire)) {
            return med9::Error::device_open("OpenPort 2.0 cable unplugged");
        }
        return next();
    };

    TempFile csv_file("med9_engine_meas_disconnect.csv");

    med9::Engine engine(
        make_test_config(),
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    engine.post(med9::CmdStartMeasuring{{1U}, false, csv_file.path.string(), {}});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Measuring &&
               s.csv_recording_active &&
               s.csv_rows_written >= 1U;
    }));

    const std::uint32_t setups_before = probe->channel_setup_calls.load();
    fail_device.store(true, std::memory_order_release);

    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && !s.last_error.empty();
    }));

    const auto after_drop = engine.snapshot();
    CHECK(!after_drop.csv_recording_active);
    CHECK(after_drop.last_error.find("unplugged") != std::string::npos);

    // Must not spin-hammer channel_setup after fatal DeviceOpen.
    const std::uint32_t setups_after_exit = probe->channel_setup_calls.load();
    CHECK(setups_after_exit - setups_before <= 2U);
    std::this_thread::sleep_for(60ms);
    CHECK(probe->channel_setup_calls.load() == setups_after_exit);
}

TEST_CASE("Engine handles UTF-8 non-ASCII data_dir, prepare_cal path, and CSV path") {
    TempDir utf8_dir(u8"med9_utf8_Jos\u00E9_\u0414");
    const std::filesystem::path data_copy = utf8_dir.path / "data";
    std::error_code ec;
    std::filesystem::create_directories(data_copy, ec);
    REQUIRE(!ec);
    for (const char* name : {"ecu_map.json", "fault_codes.json", "measuring_axx.json", "measuring_cdl.json"}) {
        std::filesystem::copy_file(
            kDataDir / name,
            data_copy / name,
            std::filesystem::copy_options::overwrite_existing,
            ec);
        REQUIRE(!ec);
    }

    const std::filesystem::path bin_path = utf8_dir.path / std::filesystem::path(u8"tune_Jos\u00E9_\u0414.bin");
    write_bytes_file(bin_path, med9::test::make_valid_bin());
    const std::filesystem::path csv_path = utf8_dir.path / std::filesystem::path(u8"log_Jos\u00E9_\u0414.csv");
    const std::filesystem::path missing_path =
        utf8_dir.path / std::filesystem::path(u8"missing_\u0414.bin");

    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    ecu->voltage_mv = 12500U;
    auto probe = std::make_shared<TransportProbe>();

    med9::EngineConfig cfg;
    cfg.data_dir = path_to_utf8_str(data_copy);
    cfg.driver_dll_path = "mock_op20pt32.dll";

    med9::Engine engine(
        cfg,
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    // 1. UTF-8 data_dir loaded catalog cleanly.
    CHECK(engine.snapshot().available_measurements.size() == 207U);

    // 2. UTF-8 prepare_cal succeeds on existing file and reports clean error on missing file (no throw).
    const auto missing = engine.prepare_cal(path_to_utf8_str(missing_path));
    CHECK(!missing.ok);
    CHECK(missing.reject_reason.find("Could not open") != std::string::npos);

    const auto ok_prep = engine.prepare_cal(path_to_utf8_str(bin_path));
    REQUIRE(ok_prep.ok);
    engine.post(med9::CmdCancelFlash{ok_prep.ticket_id});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle;
    }));

    // 3. UTF-8 CSV path writes cleanly during Measuring.
    engine.post(med9::CmdStartMeasuring{{1U}, false, path_to_utf8_str(csv_path), {}});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Measuring &&
               s.csv_recording_active &&
               s.csv_rows_written >= 1U;
    }));
    engine.post(med9::CmdStopMeasuring{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle;
    }));
    CHECK(std::filesystem::is_regular_file(csv_path));
    CHECK(read_text_file(csv_path).find("Time (s)") == 0U);
}

TEST_CASE("Engine stale CmdCancelFlash with old ticket_id does not destroy a newly staged ticket") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    ecu->voltage_mv = 12500U;
    auto probe = std::make_shared<TransportProbe>();

    std::mutex gate_mtx;
    std::condition_variable gate_cv;
    bool in_voltage_poll = false;
    bool allow_voltage_return = false;

    probe->on_read_voltage = [&]() {
        std::unique_lock<std::mutex> lock(gate_mtx);
        if (!in_voltage_poll) {
            in_voltage_poll = true;
            gate_cv.notify_all();
            gate_cv.wait_for(lock, 5s, [&] { return allow_voltage_return; });
        }
    };

    TempFile valid_file("med9_engine_cancel_ticket.bin");
    write_bytes_file(valid_file.path, med9::test::make_valid_bin());

    med9::Engine engine(
        make_test_config(),
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    {
        std::unique_lock<std::mutex> lock(gate_mtx);
        REQUIRE(gate_cv.wait_for(lock, 5s, [&] { return in_voltage_poll; }));
    }

    const auto ticket1 = engine.prepare_cal(valid_file.path.string());
    REQUIRE(ticket1.ok);
    engine.post(med9::CmdCancelFlash{ticket1.ticket_id});

    const auto ticket2 = engine.prepare_cal(valid_file.path.string());
    REQUIRE(ticket2.ok);
    REQUIRE(ticket2.ticket_id != ticket1.ticket_id);
    engine.post(med9::CmdFlashCal{ticket2.ticket_id, "FLASH"});

    {
        const std::lock_guard<std::mutex> lock(gate_mtx);
        allow_voltage_return = true;
    }
    gate_cv.notify_all();

    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle &&
               s.last_flash_verdict != med9::FlashVerdict::None;
    }));
    CHECK(engine.snapshot().last_flash_verdict == med9::FlashVerdict::Confirmed);
}

TEST_CASE("Engine clears stale flash verdict on subsequent ops and disables fast timing when Turbo is off") {
    auto ecu = std::make_shared<med9::test::FirmwareEcu>();
    ecu->voltage_mv = 12500U;
    auto probe = std::make_shared<TransportProbe>();
    std::atomic<bool> fail_setup{false};

    probe->intercept_channel_setup =
        [&](std::function<med9::Result<med9::ChannelInfo>()> next) -> med9::Result<med9::ChannelInfo> {
        if (fail_setup.load(std::memory_order_acquire)) {
            return med9::Error::device_open("sim: cable disconnected");
        }
        return next();
    };

    TempFile valid_file("med9_engine_verdict_clear.bin");
    write_bytes_file(valid_file.path, med9::test::make_valid_bin());

    med9::Engine engine(
        make_test_config(),
        [ecu, probe]() -> std::unique_ptr<med9::Transport> {
            return std::make_unique<ProbingTransport>(*ecu, probe);
        },
        []() -> std::unique_ptr<med9::Clock> {
            return std::make_unique<med9::test::VirtualClock>();
        });

    // 1. Confirmed flash sets FlashVerdict::Confirmed.
    const auto check = engine.prepare_cal(valid_file.path.string());
    REQUIRE(check.ok);
    engine.post(med9::CmdFlashCal{check.ticket_id, "FLASH"});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle &&
               s.last_flash_verdict == med9::FlashVerdict::Confirmed;
    }));

    // 2. Subsequent failed Identify clears last_flash_verdict and surfaces error banner.
    fail_setup.store(true, std::memory_order_release);
    engine.post(med9::CmdIdentify{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle && !s.last_error.empty();
    }));
    const auto err_snap = engine.snapshot();
    CHECK(err_snap.last_flash_verdict == med9::FlashVerdict::None);
    const auto banner = med9::ui::format_status_banner(err_snap);
    CHECK(banner.tone == med9::ui::Tone::Error);
    CHECK(banner.text.find("cable disconnected") != std::string::npos);

    // 3. Measuring with fast_timing=true followed by fast_timing=false rebuilds channel and disengages Turbo.
    fail_setup.store(false, std::memory_order_release);
    engine.post(med9::CmdStartMeasuring{{1U}, true, {}, {}});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Measuring && s.fast_timing_active;
    }));
    engine.post(med9::CmdStopMeasuring{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle;
    }));

    const std::uint32_t setups_before_turbo_off = probe->channel_setup_calls.load();
    engine.post(med9::CmdStartMeasuring{{1U}, false, {}, {}});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Measuring && s.measuring_samples >= 1U;
    }));
    CHECK(!engine.snapshot().fast_timing_active);
    CHECK(probe->channel_setup_calls.load() > setups_before_turbo_off);

    engine.post(med9::CmdStopMeasuring{});
    REQUIRE(wait_until(engine, [](const med9::Snapshot& s) {
        return s.activity == med9::Activity::Idle;
    }));
}
