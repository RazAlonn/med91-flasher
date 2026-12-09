#include "diag.hpp"
#include "flasher.hpp"
#include "sim/firmware_ecu.hpp"
#include "sim/frame_tap.hpp"
#include "sim/virtual_clock.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

using namespace med9;
using namespace med9::diag;
using namespace med9::test;

namespace {

class ScriptedTransport final : public Transport {
public:
    std::deque<Bytes> send_replies;
    std::deque<Bytes> recv_replies;
    std::vector<Bytes> sent;
    std::vector<bool> fast_poll_calls;
    std::uint32_t generation = 0U;
    bool device_open_fail = false;
    bool repeat_last_recv = false;
    std::atomic<bool>* abort_on_send_flag = nullptr;
    std::size_t abort_on_send_index = 0U;

    Result<ChannelInfo> channel_setup() override {
        if (device_open_fail) {
            return Error::device_open("OpenPort DLL missing");
        }
        ++generation;
        return ChannelInfo{0x300U, 0x740U, generation};
    }

    Bytes send(std::span<const std::uint8_t> kwp_msg) override {
        sent.emplace_back(kwp_msg.begin(), kwp_msg.end());
        if (abort_on_send_flag != nullptr && sent.size() == abort_on_send_index) {
            abort_on_send_flag->store(true, std::memory_order_release);
        }
        if (send_replies.empty()) {
            return {};
        }
        Bytes r = std::move(send_replies.front());
        send_replies.pop_front();
        return r;
    }

    Bytes recv() override {
        if (recv_replies.empty()) {
            return {};
        }
        if (repeat_last_recv && recv_replies.size() == 1U) {
            return recv_replies.front();
        }
        Bytes r = std::move(recv_replies.front());
        recv_replies.pop_front();
        return r;
    }

    void keep_alive() override {}
    void set_fast_poll(bool on) override { fast_poll_calls.push_back(on); }
    VoltageReading read_voltage() override { return VoltageReading::from_millivolts(12600U); }
    void close() noexcept override {}
};

std::size_t count_sid(const std::vector<Bytes>& frames, std::uint8_t sid) {
    return static_cast<std::size_t>(std::count_if(frames.begin(), frames.end(), [sid](const Bytes& f) {
        return !f.empty() && f.at(0U) == sid;
    }));
}

} // namespace

TEST_CASE("DiagSession reads measuring blocks in default session with RAII fast_poll and zero 10 85 / 27") {
    FirmwareEcu ecu;
    FrameTap tap(ecu);
    VirtualClock clock;
    DiagSession diag(tap, clock);

    const std::array<std::uint8_t, 3> groups = {1U, 2U, 115U};
    const auto res = diag.read_measuring_blocks(groups);
    REQUIRE(res.ok());
    const auto& blocks = res.value();

    REQUIRE(blocks.size() == 3U);
    CHECK(blocks.at(0U).group == 1U);
    CHECK(blocks.at(1U).group == 2U);
    CHECK(blocks.at(2U).group == 115U);
    CHECK(!blocks.at(0U).fields.empty());

    // RAII set_fast_poll(true) on entry and set_fast_poll(false) on exit:
    REQUIRE(ecu.fast_poll_calls.size() == 2U);
    CHECK(ecu.fast_poll_calls.at(0U) == true);
    CHECK(ecu.fast_poll_calls.at(1U) == false);

    // Self-healed initial channel setup once for the whole batch:
    CHECK(ecu.channel_setup_calls == 1U);
    CHECK(diag.channel_generation() == 1U);

    // Strictly default session: never emits 10 85 or 27 SA2:
    CHECK(count_sid(tap.sent, 0x10U) == 0U);
    CHECK(count_sid(tap.sent, 0x27U) == 0U);
    CHECK(count_sid(tap.sent, 0x83U) == 0U);
}

TEST_CASE("DiagSession skips NRC groups without reconnecting") {
    FirmwareEcu ecu;
    ecu.measuring_nrc_groups = {2U};
    VirtualClock clock;
    DiagSession diag(ecu, clock);

    REQUIRE(diag.reconnect("init").ok());
    CHECK(ecu.channel_setup_calls == 1U);

    const std::array<std::uint8_t, 3> groups = {1U, 2U, 3U};
    const auto res = diag.read_measuring_blocks(groups);
    REQUIRE(res.ok());
    const auto& blocks = res.value();

    REQUIRE(blocks.size() == 2U);
    CHECK(blocks.at(0U).group == 1U);
    CHECK(blocks.at(1U).group == 3U);
    // Group 2 NRC must NOT trigger a channel reconnect:
    CHECK(ecu.channel_setup_calls == 1U);
}

TEST_CASE("DiagSession stale-group resync drops mismatched reply and reads next queued reply") {
    FirmwareEcu ecu;
    VirtualClock clock;
    std::vector<std::string> logs;
    DiagCallbacks cb;
    cb.log = [&](std::string_view m) { logs.emplace_back(m); };
    DiagSession diag(ecu, clock, cb);

    REQUIRE(diag.reconnect("init").ok());

    // Queue a stale group-99 reply in front of group-2's real reply:
    ecu.stale_measuring_reply = Bytes{0x61U, 0x63U, 0x01U, 0x10U, 0x10U};

    const std::array<std::uint8_t, 2> groups = {2U, 3U};
    const auto res = diag.read_measuring_blocks(groups);
    REQUIRE(res.ok());
    const auto& blocks = res.value();

    REQUIRE(blocks.size() == 2U);
    CHECK(blocks.at(0U).group == 2U);
    CHECK(blocks.at(1U).group == 3U);
    CHECK(!logs.empty());
}

TEST_CASE("DiagSession omits group if stale-group resync also yields wrong group") {
    ScriptedTransport tx;
    VirtualClock clock;
    DiagSession diag(tx, clock);
    REQUIRE(diag.reconnect("init").ok());

    // Request group 5 -> receives stale group 1, next recv() returns stale group 4 -> must omit group 5!
    tx.send_replies.push_back(Bytes{0x61U, 0x01U, 0x01U, 0x10U, 0x10U});
    tx.recv_replies.push_back(Bytes{0x61U, 0x04U, 0x01U, 0x10U, 0x10U});

    const std::array<std::uint8_t, 1> groups = {5U};
    const auto res = diag.read_measuring_blocks(groups);
    REQUIRE(res.ok());
    CHECK(res.value().empty());
}

TEST_CASE("Fast Timing (0x83) engages via 83 00 -> 83 03, stays sticky per channel_generation, and reapplies on channel drop or external rebuild") {
    FirmwareEcu ecu;
    FrameTap tap(ecu);
    VirtualClock clock;
    DiagSession diag(tap, clock);

    const auto ft = diag.enable_fast_timing();
    REQUIRE(ft.ok());
    CHECK(ft.value() == FastTimingStatus::Engaged);
    CHECK(diag.fast_timing_enabled());
    CHECK(diag.channel_generation() == 1U);
    CHECK(diag.fast_timing_generation() == std::optional<std::uint32_t>{1U});
    CHECK(count_sid(tap.sent, 0x83U) == 2U); // 83 00 + 83 03

    // Batch on same channel_generation does NOT re-send 0x83:
    const std::array<std::uint8_t, 2> groups = {1U, 2U};
    auto r1 = diag.read_measuring_blocks(groups);
    REQUIRE(r1.ok());
    REQUIRE(r1.value().size() == 2U);
    CHECK(count_sid(tap.sent, 0x83U) == 2U);

    // Channel drops before next batch -> self-healing reconnect increments generation -> re-applies 0x83!
    ecu.kill_channel();
    auto r2 = diag.read_measuring_blocks(groups);
    REQUIRE(r2.ok());
    REQUIRE(r2.value().size() == 2U);
    CHECK(diag.channel_generation() == 2U);
    CHECK(diag.fast_timing_generation() == std::optional<std::uint32_t>{2U});
    CHECK(count_sid(tap.sent, 0x83U) == 4U);

    // External op (e.g. Identify / ReadFaults) rebuilds TP2.0 channel -> notify_channel_generation -> reapplies 0x83!
    REQUIRE(ecu.channel_setup().ok());
    CHECK(ecu.channel_generation == 3U);
    diag.notify_channel_generation(ecu.channel_generation);
    CHECK(!diag.fast_timing_generation().has_value());

    auto r3 = diag.read_measuring_blocks(groups);
    REQUIRE(r3.ok());
    REQUIRE(r3.value().size() == 2U);
    CHECK(diag.fast_timing_generation() == std::optional<std::uint32_t>{3U});
    CHECK(count_sid(tap.sent, 0x83U) == 6U);

    // Disabling fast timing rebuilds the active channel back to default timing and stops future re-applications:
    const std::uint32_t setups_before_disable = ecu.channel_setup_calls;
    REQUIRE(diag.disable_fast_timing().ok());
    CHECK(!diag.fast_timing_enabled());
    CHECK(!diag.fast_timing_generation().has_value());
    CHECK(ecu.channel_setup_calls == setups_before_disable + 1U);
    // Calling disable_fast_timing() again when already inactive does not reconnect again:
    REQUIRE(diag.disable_fast_timing().ok());
    CHECK(ecu.channel_setup_calls == setups_before_disable + 1U);

    ecu.kill_channel();
    auto r4 = diag.read_measuring_blocks(groups);
    REQUIRE(r4.ok());
    REQUIRE(r4.value().size() == 2U);
    CHECK(count_sid(tap.sent, 0x83U) == 6U);
}

TEST_CASE("Fast Timing refusal by ECU is non-sticky and does not emit doomed 83 03") {
    FirmwareEcu ecu;
    ecu.reject_fast_timing = true;
    FrameTap tap(ecu);
    VirtualClock clock;
    DiagSession diag(tap, clock);

    const auto ft = diag.enable_fast_timing();
    REQUIRE(ft.ok());
    CHECK(ft.value() == FastTimingStatus::Unsupported);
    CHECK(!diag.fast_timing_enabled());
    CHECK(!diag.fast_timing_generation().has_value());
    // Only 83 00 was sent; 83 03 must NOT be sent when 83 00 got NRC:
    CHECK(count_sid(tap.sent, 0x83U) == 1U);

    // Next channel rebuild does NOT retry 83 00:
    ecu.kill_channel();
    const std::array<std::uint8_t, 1> groups = {1U};
    const auto r = diag.read_measuring_blocks(groups);
    REQUIRE(r.ok());
    REQUIRE(r.value().size() == 1U);
    CHECK(count_sid(tap.sent, 0x83U) == 1U);
}

TEST_CASE("Fast Timing falls back to car-proven 00 FF 00 FF 00 when 83 00 returns short C3") {
    ScriptedTransport tx;
    VirtualClock clock;
    DiagSession diag(tx, clock);

    // Short C3 reply (only 2 bytes instead of >=7), followed by C3 ACK on 83 03:
    tx.send_replies.push_back(Bytes{0xC3U, 0x00U});
    tx.send_replies.push_back(Bytes{0xC3U, 0x03U});

    const auto ft = diag.enable_fast_timing();
    REQUIRE(ft.ok());
    CHECK(ft.value() == FastTimingStatus::Engaged);
    REQUIRE(tx.sent.size() == 2U);
    CHECK(tx.sent.at(0U) == Bytes{0x83U, 0x00U});
    CHECK(tx.sent.at(1U) == Bytes{0x83U, 0x03U, 0x00U, 0xFFU, 0x00U, 0xFFU, 0x00U});
}

TEST_CASE("DiagSession handles 0x78 responsePending, 0.4 s deadline, DeviceOpen fail-fast, and abort") {
    {
        // Framed 80 03 7F 21 78 responsePending followed by real 61 01 reply:
        ScriptedTransport tx;
        VirtualClock clock;
        DiagSession diag(tx, clock);
        REQUIRE(diag.reconnect("init").ok());

        tx.send_replies.push_back(Bytes{0x80U, 0x03U, 0x7FU, 0x21U, 0x78U});
        tx.recv_replies.push_back(Bytes{0x61U, 0x01U, 0x01U, 0xc8U, 0x13U});

        const std::array<std::uint8_t, 1> groups = {1U};
        const auto res = diag.read_measuring_blocks(groups);
        REQUIRE(res.ok());
        REQUIRE(res.value().size() == 1U);
        CHECK(res.value().at(0U).group == 1U);
    }
    {
        // Perpetual 0x78 (both empty follow-ups and repeated 0x78 frames) times out cleanly at deadline:
        ScriptedTransport tx;
        VirtualClock clock;
        DiagSession diag(tx, clock);
        REQUIRE(diag.reconnect("init").ok());

        tx.send_replies.push_back(Bytes{0x7FU, 0x21U, 0x78U});
        const auto ex = diag.exchange(measuring_request(1U), std::uint8_t{0x61U}, "measuring", kMeasureDeadlineSec);
        REQUIRE(!ex.ok());
        CHECK(ex.error().kind == ErrorKind::Timeout);
        CHECK(clock.now_sec() >= kMeasureDeadlineSec);

        // Repeated 0x78 frames on every recv() must also advance the clock and time out cleanly:
        const double t_before = clock.now_sec();
        tx.send_replies.push_back(Bytes{0x7FU, 0x21U, 0x78U});
        tx.recv_replies.push_back(Bytes{0x7FU, 0x21U, 0x78U});
        tx.repeat_last_recv = true;
        const auto ex2 = diag.exchange(measuring_request(1U), std::uint8_t{0x61U}, "measuring", kMeasureDeadlineSec);
        REQUIRE(!ex2.ok());
        CHECK(ex2.error().kind == ErrorKind::Timeout);
        CHECK((clock.now_sec() - t_before) >= kMeasureDeadlineSec);
    }
    {
        // DeviceOpen fails fast on enable_fast_timing (zero retries, zero sleep):
        ScriptedTransport tx;
        tx.device_open_fail = true;
        VirtualClock clock;
        DiagSession diag(tx, clock);

        const auto ft = diag.enable_fast_timing();
        REQUIRE(!ft.ok());
        CHECK(ft.error().kind == ErrorKind::DeviceOpen);
        CHECK(clock.now_sec() == 0.0);
    }
    {
        // Abort flag stops read_measuring_blocks immediately, returns Aborted, and restores set_fast_poll:
        FirmwareEcu ecu;
        VirtualClock clock;
        std::atomic<bool> stop{true};
        DiagCallbacks cb;
        cb.abort_flag = &stop;
        DiagSession diag(ecu, clock, cb);

        const std::array<std::uint8_t, 3> groups = {1U, 2U, 3U};
        const auto res = diag.read_measuring_blocks(groups);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == ErrorKind::Aborted);
        REQUIRE(ecu.fast_poll_calls.size() == 2U);
        CHECK(ecu.fast_poll_calls.at(0U) == true);
        CHECK(ecu.fast_poll_calls.at(1U) == false);
    }
}

TEST_CASE("DiagSession propagates Aborted/DeviceOpen, rejects truncated 0x7F, keeps fast_timing_generation accurate, and resyncs 0x78 after stale reply") {
    {
        // enable_fast_timing propagates Aborted during 83 00 / 83 03 instead of returning Ok(Unsupported):
        ScriptedTransport tx;
        VirtualClock clock;
        std::atomic<bool> abort_flag{false};
        DiagCallbacks cb;
        cb.abort_flag = &abort_flag;
        DiagSession diag(tx, clock, cb);

        tx.send_replies.push_back(Bytes{0xC3U, 0x00U, 0x02U, 0x01U, 0x6EU, 0x14U, 0x0AU});
        tx.abort_on_send_flag = &abort_flag;
        tx.abort_on_send_index = 1U; // abort right when 83 00 finishes, before 83 03

        const auto ft = diag.enable_fast_timing();
        REQUIRE(!ft.ok());
        CHECK(ft.error().kind == ErrorKind::Aborted);
        CHECK(!diag.fast_timing_enabled());
        CHECK(!diag.fast_timing_generation().has_value());
    }
    {
        // Failed 0x83 reapply after reconnect leaves fast_timing_generation empty, and aborted batch does not suppress later reapply:
        FirmwareEcu ecu;
        FrameTap tap(ecu);
        VirtualClock clock;
        std::atomic<bool> abort_flag{false};
        DiagCallbacks cb;
        cb.abort_flag = &abort_flag;
        DiagSession diag(tap, clock, cb);

        const auto ft = diag.enable_fast_timing();
        REQUIRE(ft.ok());
        CHECK(ft.value() == FastTimingStatus::Engaged);
        CHECK(diag.fast_timing_generation() == std::optional<std::uint32_t>{1U});

        // External rebuild to gen 2 followed by an aborted batch must NOT suppress 0x83 on the next real batch:
        REQUIRE(ecu.channel_setup().ok());
        diag.notify_channel_generation(ecu.channel_generation);
        CHECK(!diag.fast_timing_generation().has_value());

        abort_flag.store(true);
        const std::array<std::uint8_t, 1> groups = {1U};
        const auto aborted_batch = diag.read_measuring_blocks(groups);
        REQUIRE(!aborted_batch.ok());
        CHECK(aborted_batch.error().kind == ErrorKind::Aborted);
        CHECK(!diag.fast_timing_generation().has_value());
        CHECK(count_sid(tap.sent, 0x83U) == 2U);

        // Next non-aborted batch on gen 2 applies 0x83 normally:
        abort_flag.store(false);
        const auto ok_batch = diag.read_measuring_blocks(groups);
        REQUIRE(ok_batch.ok());
        REQUIRE(ok_batch.value().size() == 1U);
        CHECK(diag.fast_timing_generation() == std::optional<std::uint32_t>{2U});
        CHECK(count_sid(tap.sent, 0x83U) == 4U);

        // Now drop channel and refuse 0x83 on gen 3: fast_timing_generation must remain empty (not 3):
        ecu.reject_fast_timing = true;
        ecu.kill_channel();
        const auto fallback_batch = diag.read_measuring_blocks(groups);
        REQUIRE(fallback_batch.ok());
        REQUIRE(fallback_batch.value().size() == 1U);
        CHECK(diag.channel_generation() == 3U);
        CHECK(!diag.fast_timing_generation().has_value());
        CHECK(count_sid(tap.sent, 0x83U) == 5U);
        // Subsequent poll on gen 3 does not spam 0x83 again:
        const auto fallback_batch2 = diag.read_measuring_blocks(groups);
        REQUIRE(fallback_batch2.ok());
        CHECK(count_sid(tap.sent, 0x83U) == 5U);
    }
    {
        // Truncated 1-byte and 2-byte 0x7F negative responses are rejected even when expect_sid == nullopt:
        ScriptedTransport tx;
        VirtualClock clock;
        DiagSession diag(tx, clock);
        REQUIRE(diag.reconnect("init").ok());

        tx.send_replies.push_back(Bytes{0x7FU});
        tx.send_replies.push_back(Bytes{0x7FU, 0x21U});
        tx.send_replies.push_back(Bytes{0x80U, 0x02U, 0x7FU, 0x21U});

        for (int i = 0; i < 3; ++i) {
            const auto ex = diag.exchange(measuring_request(1U), std::nullopt, "truncated nrc", kMeasureDeadlineSec);
            REQUIRE(!ex.ok());
            CHECK(ex.error().kind == ErrorKind::Protocol);
        }
    }
    {
        // Stale-group resync waits through 0x78 responsePending before parsing the real group reply:
        ScriptedTransport tx;
        VirtualClock clock;
        DiagSession diag(tx, clock);
        REQUIRE(diag.reconnect("init").ok());

        // Group 2 gets stale group 1, then recv() delivers framed 0x78 pending, then real group 2;
        // Group 3 then receives its own group 3 reply cleanly.
        tx.send_replies.push_back(Bytes{0x61U, 0x01U, 0x01U, 0x10U, 0x10U});
        tx.recv_replies.push_back(Bytes{0x80U, 0x03U, 0x7FU, 0x21U, 0x78U});
        tx.recv_replies.push_back(Bytes{0x61U, 0x02U, 0x01U, 0x20U, 0x20U});
        tx.send_replies.push_back(Bytes{0x61U, 0x03U, 0x01U, 0x30U, 0x30U});

        const std::array<std::uint8_t, 2> groups = {2U, 3U};
        const auto res = diag.read_measuring_blocks(groups);
        REQUIRE(res.ok());
        REQUIRE(res.value().size() == 2U);
        CHECK(res.value().at(0U).group == 2U);
        CHECK(res.value().at(1U).group == 3U);
    }
    {
        // read_measuring_blocks propagates DeviceOpen on reconnect instead of returning empty:
        ScriptedTransport tx;
        VirtualClock clock;
        DiagSession diag(tx, clock);
        REQUIRE(diag.reconnect("init").ok());

        tx.device_open_fail = true;
        // No reply to 21 01 triggers self-healing reconnect -> DeviceOpen -> must propagate:
        const std::array<std::uint8_t, 1> groups = {1U};
        const auto res = diag.read_measuring_blocks(groups);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == ErrorKind::DeviceOpen);
        REQUIRE(tx.fast_poll_calls.size() == 2U);
        CHECK(tx.fast_poll_calls.at(0U) == true);
        CHECK(tx.fast_poll_calls.at(1U) == false);
    }
    {
        // disable_fast_timing propagates DeviceOpen when rebuilding an active fast-timing channel fails:
        ScriptedTransport tx;
        VirtualClock clock;
        DiagSession diag(tx, clock);

        tx.send_replies.push_back(Bytes{0xC3U, 0x00U, 0x02U, 0x01U, 0x6EU, 0x14U, 0x0AU});
        tx.send_replies.push_back(Bytes{0xC3U, 0x03U});
        const auto ft = diag.enable_fast_timing();
        REQUIRE(ft.ok());
        CHECK(ft.value() == FastTimingStatus::Engaged);

        tx.device_open_fail = true;
        const auto dis = diag.disable_fast_timing();
        REQUIRE(!dis.ok());
        CHECK(dis.error().kind == ErrorKind::DeviceOpen);
        CHECK(!diag.fast_timing_enabled());
        CHECK(!diag.fast_timing_generation().has_value());
    }
}

TEST_CASE("Prior DiagSession Fast Timing does not change flash_cal wire stream") {
    FirmwareEcu ecu;
    FrameTap tap(ecu);
    VirtualClock clock;

    // 1. Engage Fast Timing on DiagSession and read measuring blocks first:
    DiagSession diag(tap, clock);
    const auto ft = diag.enable_fast_timing();
    REQUIRE(ft.ok());
    CHECK(ft.value() == FastTimingStatus::Engaged);
    const std::array<std::uint8_t, 2> groups = {1U, 2U};
    const auto meas = diag.read_measuring_blocks(groups);
    REQUIRE(meas.ok());
    CHECK(meas.value().size() == 2U);

    // 2. Clear tap and run flash_cal - must emit zero 0x83 frames and match exact 851-frame pin.
    tap.sent.clear();
    auto prep = med9::flash::prepare_cal(make_valid_bin());
    REQUIRE(prep.ok());

    const auto verdict = med9::flash::flash_cal(std::move(prep).value(), "FLASH", tap, clock);
    REQUIRE(verdict.ok());
    CHECK(verdict.value() == med9::flash::FlashVerdict::Confirmed);
    CHECK(count_sid(tap.sent, 0x83U) == 0U);
    CHECK(tap.sent.size() == 851U);
}
