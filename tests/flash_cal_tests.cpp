#include "flasher.hpp"
#include "sim/firmware_ecu.hpp"
#include "sim/frame_tap.hpp"
#include "sim/virtual_clock.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace {

med9::flash::PreparedCal prepare_valid_cal() {
    auto res = med9::flash::prepare_cal(med9::test::make_valid_bin());
    REQUIRE(res.ok());
    return std::move(res).value();
}

} // namespace

TEST_CASE("flash_cal writes exact cal sector, preserves OS/bootloader, and finalizes ECU for boot") {
    med9::Bytes initial_flash(0x200000U, 0xA5U);
    med9::test::FirmwareEcu ecu(
        med9::Bytes{'1', 'K', '0', '9', '0', '7', '1', '1', '5', 'J'},
        0x12345678U,
        initial_flash);
    ecu.voltage_mv = 12600U;

    med9::test::VirtualClock clk;
    std::vector<std::string> logs;
    double last_progress = 0.0;
    med9::flash::FlashCallbacks cb;
    cb.log = [&logs](std::string_view s) { logs.emplace_back(s); };
    cb.progress = [&last_progress](double f, std::string_view /*msg*/) { last_progress = f; };

    const med9::Bytes bin = med9::test::make_valid_bin_with_pn("1K0907115J");
    auto cal = med9::flash::prepare_cal(bin);
    REQUIRE(cal.ok());
    const med9::Bytes expected_img(cal.value().image().begin(), cal.value().image().end());

    med9::flash::Med9Flasher f(ecu, clk, std::move(cb));
    const auto verdict = f.flash_cal(std::move(cal).value(), "FLASH");
    REQUIRE(verdict.ok());
    CHECK(verdict.value() == med9::flash::FlashVerdict::Confirmed);
    CHECK(f.ecu_checksum_confirmed());
    CHECK(f.finalize_passes() == 4U);
    CHECK(last_progress == doctest::Approx(1.0));

    // Only 0x1C0000..0x1F0000 was erased and written.
    REQUIRE(ecu.erased_regions.size() == 1U);
    CHECK(ecu.erased_regions.at(0).first == 0x1C0000U);
    CHECK(ecu.erased_regions.at(0).second == 0x1EFFFFU);

    // Bootloader + OS (0x000000..0x1C0000) and second cal sector (0x1F0000..0x200000) untouched.
    CHECK(std::equal(
        ecu.flash.begin(),
        ecu.flash.begin() + 0x1C0000,
        initial_flash.begin()));
    CHECK(std::equal(
        ecu.flash.begin() + 0x1F0000,
        ecu.flash.end(),
        initial_flash.begin() + 0x1F0000));
    // Cal sector (0x1C0000..0x1F0000) matches prepared image byte-for-byte.
    CHECK(std::equal(
        ecu.flash.begin() + 0x1C0000,
        ecu.flash.begin() + 0x1F0000,
        expected_img.begin() + 0x1C0000));

    // Finalize cleared degrade_flag so key cycle boots back into the application.
    CHECK(!ecu.degrade_flag());
    CHECK(ecu.attempts() == 1U);
    CHECK(ecu.finalized_count() == 1U);
    ecu.simulate_app_boot();
    CHECK(!ecu.in_programming_engine());
}

TEST_CASE("Voltage presence check blocks 0 mV and ReadFailed, allows >0 mV and Unavailable") {
    SUBCASE("0 mV blocks with NoVoltage and CalStage::Untouched") {
        med9::test::FirmwareEcu ecu;
        ecu.voltage_mv = 0U;
        med9::test::VirtualClock clk;
        med9::flash::CalStage stage = med9::flash::CalStage::WriteStarted;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::NoVoltage);
        CHECK(stage == med9::flash::CalStage::Untouched);
        CHECK(ecu.erased_regions.empty());
    }

    SUBCASE("ReadFailed blocks with VoltageReadFailed and CalStage::Untouched") {
        med9::test::FirmwareEcu ecu;
        ecu.voltage_read_fails = true;
        med9::test::VirtualClock clk;
        med9::flash::CalStage stage = med9::flash::CalStage::WriteStarted;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::VoltageReadFailed);
        CHECK(stage == med9::flash::CalStage::Untouched);
        CHECK(ecu.erased_regions.empty());
    }

    SUBCASE("Presence only: 1 mV passes (magnitude never gates)") {
        med9::test::FirmwareEcu ecu;
        ecu.voltage_mv = 1U;
        med9::test::VirtualClock clk;
        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk);
        REQUIRE(res.ok());
        CHECK(res.value() == med9::flash::FlashVerdict::Confirmed);
    }
}

TEST_CASE("Advisory VW part-number mismatch warns without blocking") {
    med9::test::FirmwareEcu ecu; // default part = 1K0907115J
    med9::test::VirtualClock clk;
    std::vector<std::string> logs;
    med9::flash::FlashCallbacks cb;
    cb.log = [&logs](std::string_view s) { logs.emplace_back(s); };

    auto cal = med9::flash::prepare_cal(med9::test::make_valid_bin_with_pn("8P0907115B"));
    REQUIRE(cal.ok());

    const auto res = med9::flash::flash_cal(std::move(cal).value(), "FLASH", ecu, clk, nullptr, std::move(cb));
    REQUIRE(res.ok());
    CHECK(res.value() == med9::flash::FlashVerdict::Confirmed);

    const bool saw_mismatch = std::any_of(logs.begin(), logs.end(), [](const std::string& line) {
        return line.find("MISMATCH") != std::string::npos;
    });
    CHECK(saw_mismatch);
}

TEST_CASE("10 85 refusal stops cleanly with Untouched; framed 80 LL pending succeeds") {
    SUBCASE("NRC on 10 85 stops before erase with Untouched") {
        med9::test::FirmwareEcu ecu;
        ecu.nrc_for = std::pair<std::uint8_t, std::uint8_t>{0x10U, 0x22U};
        med9::test::VirtualClock clk;
        med9::flash::CalStage stage = med9::flash::CalStage::WriteStarted;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(stage == med9::flash::CalStage::Untouched);
        CHECK(ecu.erased_regions.empty());
    }

    SUBCASE("80 03 7F 10 78 framed pending on 10 85 completes flash") {
        med9::test::FirmwareEcu ecu;
        ecu.framed_pending_on_10_85 = true;
        med9::test::VirtualClock clk;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk);
        REQUIRE(res.ok());
        CHECK(res.value() == med9::flash::FlashVerdict::Confirmed);
    }
}

TEST_CASE("Erase drop recovery, re-issue, and stale-status guards") {
    SUBCASE("Channel drop during erase with dead first reconnect recovers via reconnect_and_reauth") {
        med9::test::FirmwareEcu ecu;
        ecu.erase_resets = true;
        ecu.dead_setups_after_erase = 1U;
        med9::test::VirtualClock clk;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk);
        REQUIRE(res.ok());
        CHECK(res.value() == med9::flash::FlashVerdict::Confirmed);
        CHECK(ecu.channel_setup_calls >= 4U);
    }

    SUBCASE("NRC refusal on 31 C4 keeps CalStage::Untouched and writes nothing") {
        med9::test::FirmwareEcu ecu;
        ecu.erase_request_script.push_back(med9::Bytes{0x7FU, 0x31U, 0x33U});
        med9::test::VirtualClock clk;
        med9::flash::CalStage stage = med9::flash::CalStage::WriteStarted;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(stage == med9::flash::CalStage::Untouched);
        CHECK(ecu.erased_regions.empty());
    }

    SUBCASE("Lost first 31 C4 re-issues cleanly on fresh channel") {
        med9::test::FirmwareEcu ecu;
        ecu.erase_request_script.push_back(med9::Bytes{}); // first 31 C4 gets silence
        med9::test::VirtualClock clk;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk);
        REQUIRE(res.ok());
        CHECK(res.value() == med9::flash::FlashVerdict::Confirmed);
        CHECK(ecu.erased_regions.size() == 1U);
    }

    SUBCASE("Lost first 31 C4 AND lost re-issue fails closed without polling stale 33 C4") {
        med9::test::FirmwareEcu ecu;
        ecu.erase_request_script.push_back(med9::Bytes{});
        ecu.erase_request_script.push_back(med9::Bytes{});
        med9::test::VirtualClock clk;
        med9::flash::CalStage stage = med9::flash::CalStage::Untouched;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage);
        REQUIRE(!res.ok());
        CHECK(stage == med9::flash::CalStage::EraseMayHaveRun);
        CHECK(ecu.c4_result_polls == 0U);
        CHECK(ecu.written.empty());
    }

    SUBCASE("Double-silent 33 C4 poll refuses to write") {
        med9::test::FirmwareEcu ecu;
        ecu.force_c4_poll_silent = true;
        med9::test::VirtualClock clk;
        med9::flash::CalStage stage = med9::flash::CalStage::Untouched;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage);
        REQUIRE(!res.ok());
        CHECK(stage == med9::flash::CalStage::EraseMayHaveRun);
        CHECK(ecu.written.empty());
    }

    SUBCASE("33 C4 failing status (0x05) aborts before any write") {
        med9::test::FirmwareEcu ecu;
        ecu.c4_result_reply = med9::Bytes{0x73U, 0xC4U, 0x05U};
        med9::test::VirtualClock clk;
        med9::flash::CalStage stage = med9::flash::CalStage::Untouched;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(stage == med9::flash::CalStage::EraseMayHaveRun);
        CHECK(ecu.written.empty());
    }

    SUBCASE("Channel drop on RequestDownload (send #18) retries and succeeds") {
        med9::test::FirmwareEcu ecu;
        ecu.drop_on_send = 18U; // frame 18 is 0x34 RequestDownload
        med9::test::VirtualClock clk;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk);
        REQUIRE(res.ok());
        CHECK(res.value() == med9::flash::FlashVerdict::Confirmed);
    }
}

TEST_CASE("31 C5 / 33 C5 verdicts distinguish hard fail, ChecksumUnconfirmed, and FinalizeUnconfirmed") {
    SUBCASE("Authoritative 33 C5 NRC 0x40 fails the flash") {
        med9::test::FirmwareEcu ecu;
        ecu.force_c5_fail = true;
        med9::test::VirtualClock clk;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(res.error().message.find("0x40") != std::string::npos);
        CHECK(ecu.degrade_flag());
    }

    SUBCASE("Authoritative 31 C5 request refused with NRC fails the flash") {
        med9::test::FirmwareEcu ecu;
        ecu.c5_request_nrc = 0x22U;
        med9::test::VirtualClock clk;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(res.error().message.find("0x22") != std::string::npos);
    }

    SUBCASE("Silent authoritative 33 C5 returns ChecksumUnconfirmed and skips remaining repeats") {
        med9::test::FirmwareEcu ecu;
        ecu.force_c5_silent = true;
        med9::test::FrameTap tap(ecu);
        med9::test::VirtualClock clk;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", tap, clk);
        REQUIRE(res.ok());
        CHECK(res.value() == med9::flash::FlashVerdict::ChecksumUnconfirmed);

        // Authoritative C5 + only 1 finalize attempt (skipped remaining 3 after double silence).
        std::size_t c5_requests = 0U;
        for (const med9::Bytes& m : tap.sent) {
            if (m.size() >= 2U && m.at(0) == 0x31U && m.at(1) == 0xC5U) {
                ++c5_requests;
            }
        }
        CHECK(c5_requests == 2U);
    }

    SUBCASE("Partial finalize burst returns FinalizeUnconfirmed") {
        med9::test::FirmwareEcu ecu;
        ecu.c5_silent_after_results = 3U; // 1 authoritative + 2 finalize passes, then silent
        med9::test::VirtualClock clk;
        med9::flash::Med9Flasher f(ecu, clk);

        const auto res = f.flash_cal(prepare_valid_cal(), "FLASH");
        REQUIRE(res.ok());
        CHECK(res.value() == med9::flash::FlashVerdict::FinalizeUnconfirmed);
        CHECK(f.ecu_checksum_confirmed());
        CHECK(f.finalize_passes() == 2U);
    }
}

TEST_CASE("Operator abort boundaries preserve truthful CalStage and recoverable state") {
    SUBCASE("Abort during 10 85 pending leaves CalStage::Untouched") {
        med9::test::FirmwareEcu ecu;
        ecu.pending_on_10_85 = true;
        ecu.abort_on_10_85 = true;
        std::atomic<bool> abort_flag{false};
        ecu.abort_hook = &abort_flag;

        med9::test::VirtualClock clk;
        med9::flash::FlashCallbacks cb;
        cb.abort_flag = &abort_flag;
        med9::flash::CalStage stage = med9::flash::CalStage::WriteStarted;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage, std::move(cb));
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Aborted);
        CHECK(stage == med9::flash::CalStage::Untouched);
        CHECK(ecu.erased_regions.empty());
    }

    SUBCASE("Abort during 31 C4 pending reports CalStage::EraseMayHaveRun") {
        med9::test::FirmwareEcu ecu;
        ecu.abort_on_erase_request = true;
        std::atomic<bool> abort_flag{false};
        ecu.abort_hook = &abort_flag;

        med9::test::VirtualClock clk;
        med9::flash::FlashCallbacks cb;
        cb.abort_flag = &abort_flag;
        med9::flash::CalStage stage = med9::flash::CalStage::Untouched;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage, std::move(cb));
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Aborted);
        CHECK(stage == med9::flash::CalStage::EraseMayHaveRun);
        CHECK(ecu.written.empty());
    }

    SUBCASE("Abort mid-transfer stops at frame boundary with CalStage::WriteStarted") {
        med9::test::FirmwareEcu ecu;
        ecu.abort_on_send = 30U; // mid-way into early 0x36 frames
        std::atomic<bool> abort_flag{false};
        ecu.abort_hook = &abort_flag;

        med9::test::VirtualClock clk;
        med9::flash::FlashCallbacks cb;
        cb.abort_flag = &abort_flag;
        med9::flash::CalStage stage = med9::flash::CalStage::Untouched;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, &stage, std::move(cb));
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Aborted);
        CHECK(stage == med9::flash::CalStage::WriteStarted);
        CHECK(!ecu.written.empty());
    }

    SUBCASE("Abort during authoritative 33 C5 poll reports ChecksumUnconfirmed (not Aborted)") {
        med9::test::FirmwareEcu ecu;
        ecu.abort_on_c5_result = true;
        ecu.force_c5_silent = true;
        std::atomic<bool> abort_flag{false};
        ecu.abort_hook = &abort_flag;

        med9::test::VirtualClock clk;
        med9::flash::FlashCallbacks cb;
        cb.abort_flag = &abort_flag;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", ecu, clk, nullptr, std::move(cb));
        REQUIRE(res.ok());
        CHECK(res.value() == med9::flash::FlashVerdict::ChecksumUnconfirmed);
    }
}

TEST_CASE("Med9Flasher rejects stale RIDs, truncated authoritative NRCs, and post-reconnect aborts") {
    class InterceptTransport final : public med9::Transport {
    public:
        explicit InterceptTransport(med9::Transport& inner) : inner_(inner) {}

        med9::Result<med9::ChannelInfo> channel_setup() override {
            if (on_channel_setup) {
                on_channel_setup();
            }
            return inner_.channel_setup();
        }
        med9::Bytes send(std::span<const std::uint8_t> kwp_msg) override {
            if (override_send) {
                if (auto alt = override_send(kwp_msg); alt.has_value()) {
                    return *alt;
                }
            }
            return inner_.send(kwp_msg);
        }
        med9::Bytes recv() override { return inner_.recv(); }
        void keep_alive() override { inner_.keep_alive(); }
        void set_fast_poll(bool on) override { inner_.set_fast_poll(on); }
        med9::VoltageReading read_voltage() override { return inner_.read_voltage(); }
        void close() noexcept override { inner_.close(); }

        std::function<void()> on_channel_setup;
        std::function<std::optional<med9::Bytes>(std::span<const std::uint8_t>)> override_send;

    private:
        med9::Transport& inner_;
    };

    SUBCASE("Stale 73 C4 00 during authoritative 33 C5 is rejected while real 33 C5 fails") {
        med9::test::FirmwareEcu ecu;
        ecu.force_c5_fail = true;
        InterceptTransport tx(ecu);
        bool injected_stale = false;
        tx.override_send = [&injected_stale](std::span<const std::uint8_t> msg) -> std::optional<med9::Bytes> {
            if (!injected_stale && msg.size() >= 2U && msg[0] == 0x33U && msg[1] == 0xC5U) {
                injected_stale = true;
                return med9::Bytes{0x73U, 0xC4U, 0x00U};
            }
            return std::nullopt;
        };

        med9::test::VirtualClock clk;
        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", tx, clk);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(res.error().message.find("0x40") != std::string::npos);
        CHECK(injected_stale);
        CHECK(ecu.degrade_flag());
    }

    SUBCASE("Wrong-RID 71 C5 reply to 31 C4 erase fails before any write") {
        med9::test::FirmwareEcu ecu;
        InterceptTransport tx(ecu);
        tx.override_send = [](std::span<const std::uint8_t> msg) -> std::optional<med9::Bytes> {
            if (msg.size() >= 2U && msg[0] == 0x31U && msg[1] == 0xC4U) {
                return med9::Bytes{0x71U, 0xC5U};
            }
            return std::nullopt;
        };

        med9::test::VirtualClock clk;
        med9::flash::CalStage stage = med9::flash::CalStage::Untouched;
        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", tx, clk, &stage);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(stage == med9::flash::CalStage::EraseMayHaveRun);
        CHECK(ecu.written.empty());
    }

    SUBCASE("Wrong-RID 71 C4 reply to authoritative 31 C5 fails checksum verification") {
        med9::test::FirmwareEcu ecu;
        InterceptTransport tx(ecu);
        tx.override_send = [](std::span<const std::uint8_t> msg) -> std::optional<med9::Bytes> {
            if (msg.size() >= 2U && msg[0] == 0x31U && msg[1] == 0xC5U) {
                return med9::Bytes{0x71U, 0xC4U, 0x05U};
            }
            return std::nullopt;
        };

        med9::test::VirtualClock clk;
        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", tx, clk);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(ecu.degrade_flag());
    }

    SUBCASE("Truncated {7F, 33} NRC on authoritative 33 C5 fails with Protocol") {
        med9::test::FirmwareEcu ecu;
        InterceptTransport tx(ecu);
        tx.override_send = [](std::span<const std::uint8_t> msg) -> std::optional<med9::Bytes> {
            if (msg.size() >= 2U && msg[0] == 0x33U && msg[1] == 0xC5U) {
                return med9::Bytes{0x7FU, 0x33U};
            }
            return std::nullopt;
        };

        med9::test::VirtualClock clk;
        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", tx, clk);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(res.error().message.find("truncated") != std::string::npos);
        CHECK(ecu.degrade_flag());
    }

    SUBCASE("Truncated {7F, 31} NRC on authoritative 31 C5 fails with Protocol") {
        med9::test::FirmwareEcu ecu;
        InterceptTransport tx(ecu);
        tx.override_send = [](std::span<const std::uint8_t> msg) -> std::optional<med9::Bytes> {
            if (msg.size() >= 2U && msg[0] == 0x31U && msg[1] == 0xC5U) {
                return med9::Bytes{0x7FU, 0x31U};
            }
            return std::nullopt;
        };

        med9::test::VirtualClock clk;
        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", tx, clk);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(res.error().message.find("truncated") != std::string::npos);
        CHECK(ecu.degrade_flag());
    }

    SUBCASE("Abort during reconnect_and_reauth prevents re-issuing destructive 31 C4 erase") {
        med9::test::FirmwareEcu ecu;
        ecu.erase_request_script.push_back(med9::Bytes{}); // first 31 C4 dropped on wire (never ran)
        InterceptTransport tx(ecu);
        std::atomic<bool> abort_flag{false};
        std::uint32_t setup_count = 0U;
        tx.on_channel_setup = [&setup_count, &abort_flag]() {
            ++setup_count;
            // 1 = Initial, 2 = AfterProgramming, 3 = AfterErase (inside reconnect_and_reauth).
            if (setup_count == 3U) {
                abort_flag.store(true, std::memory_order_seq_cst);
            }
        };

        med9::test::VirtualClock clk;
        med9::flash::FlashCallbacks cb;
        cb.abort_flag = &abort_flag;
        med9::flash::CalStage stage = med9::flash::CalStage::Untouched;

        const auto res = med9::flash::flash_cal(prepare_valid_cal(), "FLASH", tx, clk, &stage, std::move(cb));
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Aborted);
        CHECK(ecu.erased_regions.empty());
        CHECK(!ecu.degrade_flag());
    }
}
