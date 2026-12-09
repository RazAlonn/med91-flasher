#include "flasher.hpp"
#include "sim/firmware_ecu.hpp"
#include "sim/frame_tap.hpp"
#include "sim/virtual_clock.hpp"

#include <doctest/doctest.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace {

// Minimal transport that answers every send/recv with the same canned reply.
class ConstantReplyTransport final : public med9::Transport {
public:
    explicit ConstantReplyTransport(med9::Bytes reply) : reply_(std::move(reply)) {}

    med9::Result<med9::ChannelInfo> channel_setup() override {
        return med9::ChannelInfo{0x740U, 0x300U, 1U};
    }
    med9::Bytes send(std::span<const std::uint8_t> /*kwp_msg*/) override { return reply_; }
    med9::Bytes recv() override { return reply_; }
    void keep_alive() override { ++keep_alive_calls; }
    void set_fast_poll(bool on) override { fast_poll_calls.push_back(on); }
    med9::VoltageReading read_voltage() override { return med9::VoltageReading::unavailable(); }
    void close() noexcept override {}

    std::vector<bool> fast_poll_calls;
    std::uint32_t keep_alive_calls = 0U;

private:
    med9::Bytes reply_;
};

} // namespace

TEST_CASE("wedge_hint returns actionable guidance only for measured voltage") {
    const auto powered = med9::flash::wedge_hint(med9::VoltageReading::from_millivolts(12400U));
    CHECK(powered.find("replug") != std::string_view::npos);

    const auto zero_v = med9::flash::wedge_hint(med9::VoltageReading::from_millivolts(0U));
    CHECK(zero_v.find("ignition") != std::string_view::npos);
    CHECK(zero_v.find("replug") == std::string_view::npos);

    CHECK(med9::flash::wedge_hint(med9::VoltageReading::unavailable("none")).empty());
    CHECK(med9::flash::wedge_hint(med9::VoltageReading::read_failed("ioctl")).empty());
}

TEST_CASE("poll_routine distinguishes pending timeout, silent drop, and hard NRC") {
    SUBCASE("7F 33 78 pending throughout budget says ECU kept answering") {
        ConstantReplyTransport tx(med9::Bytes{0x7FU, 0x33U, 0x78U});
        med9::test::VirtualClock clk;
        med9::flash::Med9Flasher f(tx, clk);

        const auto res = f.poll_routine(0xC4U, "erase", 5.0);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Timeout);
        CHECK(res.error().message.find("kept answering") != std::string::npos);
        REQUIRE(tx.fast_poll_calls.size() == 2U);
        CHECK(tx.fast_poll_calls.at(0) == true);
        CHECK(tx.fast_poll_calls.at(1) == false);
    }

    SUBCASE("Hard NRC 0x40 fails immediately and preserves code in message") {
        ConstantReplyTransport tx(med9::Bytes{0x7FU, 0x33U, 0x40U});
        med9::test::VirtualClock clk;
        med9::flash::Med9Flasher f(tx, clk);

        const auto res = f.poll_routine(0xC5U, "checksum", 5.0);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Protocol);
        CHECK(res.error().message.find("0x40") != std::string::npos);
        CHECK(f.last_nrc() == std::optional<std::uint8_t>{0x40U});
        REQUIRE(tx.fast_poll_calls.size() == 2U);
        CHECK(tx.fast_poll_calls.at(1) == false);
    }

    SUBCASE("Empty replies throughout budget report dropped channel") {
        ConstantReplyTransport tx(med9::Bytes{});
        med9::test::VirtualClock clk;
        med9::flash::Med9Flasher f(tx, clk);

        const auto res = f.poll_routine(0xC4U, "erase", 5.0);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Timeout);
        CHECK(res.error().message.find("no reply seen") != std::string::npos);
    }
}

TEST_CASE("reconnect fails fast on DeviceOpen, retries Link, and honours abort") {
    SUBCASE("DeviceOpen fails on attempt 1 without sleeping or retrying") {
        med9::test::FirmwareEcu ecu;
        ecu.channel_setup_device_open_fail = true;
        med9::test::VirtualClock clk;
        med9::flash::Med9Flasher f(ecu, clk);

        const auto r = f.reconnect(med9::flash::ReconnectReason::Initial);
        REQUIRE(!r.ok());
        CHECK(r.error().kind == med9::ErrorKind::DeviceOpen);
        CHECK(ecu.channel_setup_calls == 1U);
        CHECK(clk.now_sec() == doctest::Approx(0.0));
    }

    SUBCASE("Initial Link failure retries and succeeds on attempt 3") {
        med9::test::FirmwareEcu ecu;
        ecu.channel_setup_failures = 2U;
        med9::test::VirtualClock clk;
        med9::flash::Med9Flasher f(ecu, clk);

        const auto r = f.reconnect(med9::flash::ReconnectReason::Initial);
        REQUIRE(r.ok());
        CHECK(ecu.channel_setup_calls == 3U);
        CHECK(f.channel_generation() == 1U);
        // Attempt 1 immediate, attempts 2 and 3 sleep 1.0s each.
        CHECK(clk.now_sec() == doctest::Approx(2.0));
    }

    SUBCASE("Exhausted Initial reconnect appends wedge_hint when OBD powered") {
        med9::test::FirmwareEcu ecu;
        ecu.channel_setup_failures = 20U;
        ecu.voltage_mv = 12300U;
        med9::test::VirtualClock clk;
        med9::flash::Med9Flasher f(ecu, clk);

        const auto r = f.reconnect(med9::flash::ReconnectReason::Initial);
        REQUIRE(!r.ok());
        CHECK(r.error().kind == med9::ErrorKind::Link);
        CHECK(ecu.channel_setup_calls == med9::flash::kReconnectTries);
        CHECK(r.error().message.find("replug") != std::string::npos);
    }

    SUBCASE("Abort flag stops reconnect between attempts") {
        med9::test::FirmwareEcu ecu;
        ecu.channel_setup_failures = 10U;
        std::atomic<bool> abort_flag{false};
        ecu.abort_hook = &abort_flag;
        ecu.abort_on_channel_setup = 2U;

        med9::test::VirtualClock clk;
        med9::flash::FlashCallbacks cb;
        cb.abort_flag = &abort_flag;
        med9::flash::Med9Flasher f(ecu, clk, std::move(cb));

        const auto r = f.reconnect(med9::flash::ReconnectReason::Initial);
        REQUIRE(!r.ok());
        CHECK(r.error().kind == med9::ErrorKind::Aborted);
        CHECK(ecu.channel_setup_calls == 2U);
    }
}

TEST_CASE("exchange strips 80 LL framed 0x78 responsePending and waits for final reply") {
    med9::test::FirmwareEcu ecu;
    ecu.framed_pending_on_10_85 = true;
    med9::test::VirtualClock clk;

    std::vector<med9::flash::FrameRecord> records;
    med9::flash::FlashCallbacks cb;
    cb.frame_log = [&records](const med9::flash::FrameRecord& rec) {
        records.push_back(rec);
    };

    med9::flash::Med9Flasher f(ecu, clk, std::move(cb));
    REQUIRE(f.reconnect(med9::flash::ReconnectReason::Initial).ok());

    const auto key = f.security_access(false);
    REQUIRE(key.ok());
    CHECK(key.value() != 0U);
    // SA2 time-gate floor (0.10 s) was respected.
    CHECK(clk.now_sec() >= med9::flash::kSeedGapSec);

    // 10 85 returns 80 03 7F 10 78 first, then 50 85 on recv().
    const med9::Bytes start_prog{0x10U, 0x85U};
    const auto prog = f.exchange(start_prog, 0x50U, "start programming", 6.0);
    REQUIRE(prog.ok());
    CHECK(prog.value() == med9::Bytes{0x50U, 0x85U});
    CHECK(ecu.in_programming_engine());
    CHECK(records.size() == 3U); // 27 01, 27 02, 10 85
}

TEST_CASE("read_ecu_ident reads all 5 car-proven LIDs and security_access rejects short seed") {
    med9::test::FirmwareEcu ecu;
    med9::test::FrameTap tap(ecu);
    med9::test::VirtualClock clk;
    med9::flash::Med9Flasher f(tap, clk);

    REQUIRE(f.reconnect(med9::flash::ReconnectReason::Initial).ok());
    const med9::Bytes ident = f.read_ecu_ident();
    CHECK(!ident.empty());
    REQUIRE(f.ecu_ident_lids().size() == 5U);
    CHECK(f.ecu_ident_lids().at(0).lid == 0x86U);
    CHECK(f.ecu_ident_lids().at(1).lid == 0x92U);
    CHECK(f.ecu_ident_lids().at(2).lid == 0x94U);
    CHECK(f.ecu_ident_lids().at(3).lid == 0x9BU);
    CHECK(f.ecu_ident_lids().at(4).lid == 0x9CU);

    // Short seed reply (<6 bytes) must fail cleanly with ErrorKind::Protocol.
    ecu.short_seed = true;
    const auto bad = f.security_access(false);
    REQUIRE(!bad.ok());
    CHECK(bad.error().kind == med9::ErrorKind::Protocol);
    CHECK(bad.error().message.find("short reply") != std::string::npos);
}

TEST_CASE("poll_routine ignores mismatched routine IDs in 0x73 replies") {
    class ScriptedReplyTransport final : public med9::Transport {
    public:
        explicit ScriptedReplyTransport(std::vector<med9::Bytes> replies)
            : replies_(std::move(replies)) {}

        med9::Result<med9::ChannelInfo> channel_setup() override {
            return med9::ChannelInfo{0x740U, 0x300U, 1U};
        }
        med9::Bytes send(std::span<const std::uint8_t> /*kwp_msg*/) override {
            ++send_calls;
            if (idx_ < replies_.size()) {
                return replies_.at(idx_++);
            }
            return {};
        }
        med9::Bytes recv() override { return {}; }
        void keep_alive() override {}
        void set_fast_poll(bool /*on*/) override {}
        med9::VoltageReading read_voltage() override { return med9::VoltageReading::unavailable(); }
        void close() noexcept override {}

        std::uint32_t send_calls = 0U;

    private:
        std::vector<med9::Bytes> replies_;
        std::size_t idx_ = 0U;
    };

    // Stale 73 C4 00 and truncated 73 must be ignored while polling 0xC5; then 73 C5 00 succeeds.
    ScriptedReplyTransport tx({
        med9::Bytes{0x73U, 0xC4U, 0x00U},
        med9::Bytes{0x73U},
        med9::Bytes{0x73U, 0xC5U, 0x00U},
    });
    med9::test::VirtualClock clk;
    med9::flash::Med9Flasher f(tx, clk);

    const auto res = f.poll_routine(0xC5U, "checksum", 5.0);
    REQUIRE(res.ok());
    CHECK(res.value() == med9::Bytes{0x73U, 0xC5U, 0x00U});
    CHECK(tx.send_calls == 3U);
}

TEST_CASE("security_access and read_ecu_ident validate echoed subfunction/LID and respect pre-send abort") {
    class InterceptTransport final : public med9::Transport {
    public:
        explicit InterceptTransport(med9::Transport& inner) : inner_(inner) {}

        med9::Result<med9::ChannelInfo> channel_setup() override { return inner_.channel_setup(); }
        med9::Bytes send(std::span<const std::uint8_t> kwp_msg) override {
            ++send_calls;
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

        std::function<std::optional<med9::Bytes>(std::span<const std::uint8_t>)> override_send;
        std::uint32_t send_calls = 0U;

    private:
        med9::Transport& inner_;
    };

    SUBCASE("security_access rejects stale 67 01 on 27 02 and wrong subfunction on 27 01") {
        med9::test::FirmwareEcu ecu;
        InterceptTransport tx(ecu);
        med9::test::VirtualClock clk;
        med9::flash::Med9Flasher f(tx, clk);
        REQUIRE(f.reconnect(med9::flash::ReconnectReason::Initial).ok());

        tx.override_send = [](std::span<const std::uint8_t> msg) -> std::optional<med9::Bytes> {
            if (msg.size() >= 2U && msg[0] == 0x27U && msg[1] == 0x02U) {
                return med9::Bytes{0x67U, 0x01U, 0x12U, 0x34U, 0x56U, 0x78U};
            }
            return std::nullopt;
        };
        const auto bad_key_reply = f.security_access(true);
        REQUIRE(!bad_key_reply.ok());
        CHECK(bad_key_reply.error().kind == med9::ErrorKind::Protocol);

        tx.override_send = [](std::span<const std::uint8_t> msg) -> std::optional<med9::Bytes> {
            if (msg.size() >= 2U && msg[0] == 0x27U && msg[1] == 0x01U) {
                return med9::Bytes{0x67U, 0x02U, 0x12U, 0x34U, 0x56U, 0x78U};
            }
            return std::nullopt;
        };
        const auto bad_seed_sub = f.security_access(true);
        REQUIRE(!bad_seed_sub.ok());
        CHECK(bad_seed_sub.error().kind == med9::ErrorKind::Protocol);
    }

    SUBCASE("read_ecu_ident ignores mismatched echoed LID 5A 9B when querying 1A 9C") {
        med9::test::FirmwareEcu ecu;
        InterceptTransport tx(ecu);
        med9::test::VirtualClock clk;
        med9::flash::Med9Flasher f(tx, clk);
        REQUIRE(f.reconnect(med9::flash::ReconnectReason::Initial).ok());

        tx.override_send = [](std::span<const std::uint8_t> msg) -> std::optional<med9::Bytes> {
            if (msg.size() >= 2U && msg[0] == 0x1AU && msg[1] == 0x9CU) {
                return med9::Bytes{0x5AU, 0x9BU, 'S', 'T', 'A', 'L', 'E'};
            }
            return std::nullopt;
        };
        (void)f.read_ecu_ident();
        REQUIRE(f.ecu_ident_lids().size() == 4U);
        for (const auto& entry : f.ecu_ident_lids()) {
            CHECK(entry.lid != 0x9CU);
        }
    }

    SUBCASE("pre-set abort flag prevents security_access and exchange from sending any frame") {
        med9::test::FirmwareEcu ecu;
        InterceptTransport tx(ecu);
        med9::test::VirtualClock clk;
        std::atomic<bool> abort_flag{true};
        med9::flash::FlashCallbacks cb;
        cb.abort_flag = &abort_flag;
        med9::flash::Med9Flasher f(tx, clk, std::move(cb));

        const auto sa_res = f.security_access(true);
        REQUIRE(!sa_res.ok());
        CHECK(sa_res.error().kind == med9::ErrorKind::Aborted);
        CHECK(tx.send_calls == 0U);

        const med9::Bytes req{0x1AU, 0x9BU};
        const auto ex_res = f.exchange(req, 0x5AU, "read id", 5.0);
        REQUIRE(!ex_res.ok());
        CHECK(ex_res.error().kind == med9::ErrorKind::Aborted);
        CHECK(tx.send_calls == 0U);
    }
}
