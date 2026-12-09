#include "openport_tp20.hpp"
#include "link/private/openport_test_hooks.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace lp = med9::link_private;

constexpr std::uint32_t kBroadcastId = 0x200U;
constexpr std::uint8_t kOpSetup = 0xC0U;
constexpr std::uint8_t kOpSetupOk = 0xD0U;
constexpr std::uint8_t kOpParamReq = 0xA0U;
constexpr std::uint8_t kOpParamResp = 0xA1U;
constexpr std::uint8_t kOpChanTest = 0xA3U;
constexpr std::uint8_t kOpBreak = 0xA4U;
constexpr std::uint8_t kOpDisconnect = 0xA8U;
constexpr std::uint8_t kDataBlockLast = 0x0U;
constexpr std::uint8_t kDataLastAck = 0x1U;
constexpr std::uint8_t kDataMore = 0x2U;
constexpr std::uint8_t kAckNotReady = 0x9U;
constexpr std::uint8_t kAckReady = 0xBU;

std::uint8_t hdr(std::uint8_t op, std::uint8_t seq) noexcept {
    return static_cast<std::uint8_t>((op << 4U) | (seq & 0x0FU));
}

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

class VirtualTestClock final : public med9::Clock {
public:
    double now = 0.0;

    [[nodiscard]] double now_sec() const override {
        return now;
    }

    void sleep_sec(double secs) override {
        if (secs > 0.0) {
            now += secs;
        }
    }
};

struct MockState {
    std::deque<lp::CanFrame> reads;
    std::deque<lp::RawCanFrame> raw_reads;
    std::vector<lp::CanFrame> writes;
    std::optional<std::uint8_t> pending_ack;
    std::uint32_t ack_id = 0x300U;
    bool auto_ack = true;
    med9::Result<std::uint32_t> vbatt = med9::Error::link("mock: no vbatt");
    bool fail_writes = false;
    bool dead = false;
    bool support_periodic = false;
    std::uint32_t next_periodic_id = 1U;
    std::deque<std::vector<lp::CanFrame>> reads_on_periodic;
    std::vector<std::string> events;
    std::optional<lp::CanFrame> endless;
    std::uint32_t endless_limit = 0U;
    std::uint32_t endless_served = 0U;
    VirtualTestClock* clock = nullptr;
    bool ignore_stale_drain = true;
    bool drain_done = false;
    std::function<std::optional<med9::Error>(std::uint32_t, std::span<const std::uint8_t>)> write_error_hook;
    std::function<void(std::uint32_t)> on_read_hook;
};

class MockJ2534Port final : public lp::J2534Port {
public:
    explicit MockJ2534Port(std::shared_ptr<MockState> state) : st_(std::move(state)) {}

    med9::Done write_can(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t /*timeout_ms*/) override {
        st_->drain_done = true;
        st_->writes.push_back(lp::CanFrame{can_id, med9::Bytes(data.begin(), data.end())});
        if (!data.empty() && data[0] == kOpParamReq) {
            st_->events.emplace_back("write_a0");
        }
        if (st_->write_error_hook) {
            if (auto err = st_->write_error_hook(can_id, data); err.has_value()) {
                return std::move(*err);
            }
        }
        if (st_->fail_writes) {
            return med9::Error::link("mock: write_can failed");
        }
        if (st_->auto_ack && can_id != kBroadcastId && !data.empty()) {
            const auto op = static_cast<std::uint8_t>(data[0] >> 4U);
            if (op == kDataBlockLast || op == kDataLastAck) {
                st_->pending_ack = static_cast<std::uint8_t>(((data[0] & 0x0FU) + 1U) & 0x0FU);
            }
        }
        return med9::ok();
    }

    med9::Result<std::optional<lp::CanFrame>> read_can(std::uint32_t timeout_ms) override {
        if (st_->dead) {
            return med9::Error::device_open("mock: device gone");
        }
        if (st_->ignore_stale_drain && !st_->drain_done && timeout_ms <= 20U) {
            return std::optional<lp::CanFrame>{std::nullopt}; // Stale-drain sees empty bus.
        }
        if (st_->on_read_hook) {
            st_->on_read_hook(timeout_ms);
        }
        if (st_->pending_ack.has_value()) {
            const std::uint8_t seq = *st_->pending_ack;
            st_->pending_ack.reset();
            return std::optional<lp::CanFrame>{
                lp::CanFrame{st_->ack_id, {static_cast<std::uint8_t>((kAckReady << 4U) | seq)}}};
        }
        if (!st_->reads.empty()) {
            lp::CanFrame next = std::move(st_->reads.front());
            st_->reads.pop_front();
            return std::optional<lp::CanFrame>{std::move(next)};
        }
        if (st_->endless.has_value()) {
            ++st_->endless_served;
            if (st_->clock != nullptr) {
                st_->clock->sleep_sec(0.005);
            }
            if (st_->endless_served > st_->endless_limit) {
                return std::optional<lp::CanFrame>{lp::CanFrame{st_->endless->can_id, {kOpDisconnect}}};
            }
            return std::optional<lp::CanFrame>{*st_->endless};
        }
        if (st_->clock != nullptr) {
            st_->clock->sleep_sec(static_cast<double>(timeout_ms) / 1000.0);
        }
        return std::optional<lp::CanFrame>{std::nullopt};
    }

    med9::Result<std::optional<lp::RawCanFrame>> read_raw(std::uint32_t timeout_ms) override {
        if (st_->dead) {
            return med9::Error::device_open("mock: device gone");
        }
        if (!st_->raw_reads.empty()) {
            lp::RawCanFrame next = std::move(st_->raw_reads.front());
            st_->raw_reads.pop_front();
            return std::optional<lp::RawCanFrame>{std::move(next)};
        }
        if (st_->clock != nullptr) {
            st_->clock->sleep_sec(static_cast<double>(timeout_ms) / 1000.0);
        }
        return std::optional<lp::RawCanFrame>{std::nullopt};
    }

    med9::Result<std::uint32_t> read_vbatt() override {
        if (st_->dead) {
            return med9::Error::device_open("mock: device gone");
        }
        return st_->vbatt;
    }

    void close() noexcept override {
        st_->events.emplace_back("close");
    }

    med9::Result<std::uint32_t> start_periodic(
        std::uint32_t /*can_id*/,
        std::span<const std::uint8_t> /*data*/,
        std::uint32_t /*interval_ms*/) override {
        if (!st_->support_periodic) {
            return med9::Error::link("periodic not supported in mock");
        }
        st_->drain_done = true;
        const std::uint32_t mid = st_->next_periodic_id++;
        st_->events.push_back("start_periodic:" + std::to_string(mid));
        if (!st_->reads_on_periodic.empty()) {
            auto batch = std::move(st_->reads_on_periodic.front());
            st_->reads_on_periodic.pop_front();
            for (auto& f : batch) {
                st_->reads.push_back(std::move(f));
            }
        }
        return mid;
    }

    void stop_periodic(std::uint32_t msg_id) noexcept override {
        try {
            st_->events.push_back("stop_periodic:" + std::to_string(msg_id));
        } catch (...) {
        }
    }

private:
    std::shared_ptr<MockState> st_;
};

struct Rig {
    EnvGuard capture_guard{"MED9_CAPTURE_PATH"};
    VirtualTestClock clock;
    std::shared_ptr<MockState> st = std::make_shared<MockState>();
    std::unique_ptr<med9::OpenPortTp20> tp;

    explicit Rig(std::vector<lp::CanFrame> reads = {}, med9::Result<std::uint32_t> vbatt = med9::Error::link("mock: no vbatt"))
        : st(std::make_shared<MockState>()) {
        // Redirect capture output during tests so the user's default temp capture file stays untouched.
        const auto sink = std::filesystem::temp_directory_path() / "med9_nonexistent_tp20_test_dir" / "cap.log";
        capture_guard.set(sink.string());
        st->reads = std::deque<lp::CanFrame>(reads.begin(), reads.end());
        st->vbatt = std::move(vbatt);
        st->clock = &clock;
        tp = lp::OpenPortTestAccess::create_with_port(0x01U, std::make_unique<MockJ2534Port>(st), &clock);
    }
};

std::vector<lp::CanFrame> make_d0_a1() {
    return {
        lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x40U, 0x07U, 0x01U}}, // rx=0x300, tx=0x740
        lp::CanFrame{0x300U, {kOpParamResp, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU}},
    };
}

} // namespace

TEST_CASE("OpenPortTp20 channel_setup parses 0xD0 and negotiates normal 0xA1") {
    Rig r(make_d0_a1());
    const auto res = r.tp->channel_setup();
    REQUIRE(res.ok());
    CHECK(res.value().rx == 0x300U);
    CHECK(res.value().tx == 0x740U);
    CHECK(res.value().generation == 1U);

    const bool sent_c0 = std::any_of(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
        return f.can_id == kBroadcastId && f.data.size() == 7U && f.data[1] == kOpSetup;
    });
    const bool sent_a0 = std::any_of(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
        return f.can_id == 0x740U &&
               f.data == med9::Bytes{0xA0U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU};
    });
    CHECK(sent_c0);
    CHECK(sent_a0);
}

TEST_CASE("OpenPortTp20 channel_setup handles reversed ECU-initiated 0xA0") {
    Rig r({
        lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x40U, 0x07U, 0x01U}},
        lp::CanFrame{0x300U, {kOpParamReq, 0x0FU, 0xC1U, 0xFFU, 0x41U, 0xFFU}},
    });
    const auto res = r.tp->channel_setup();
    REQUIRE(res.ok());
    CHECK(res.value().rx == 0x300U);
    CHECK(res.value().tx == 0x740U);

    const bool answered_a1 = std::any_of(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
        return f.can_id == 0x740U && f.data.size() == 6U && f.data[0] == kOpParamResp;
    });
    CHECK(answered_a1);
}

TEST_CASE("OpenPortTp20 periodic 0xC0 stops before 0xA0, re-arms on missed window, and locks") {
    EnvGuard no_per("MED9_OPENPORT_NO_PERIODIC");
    no_per.set("");

    // First periodic arm gets 0xD0 but ECU ignores 0xA0 (window missed -> re-arm);
    // second periodic arm gets 0xD0 + 0xA1 -> channel locks cleanly.
    Rig r;
    r.st->support_periodic = true;
    r.st->reads_on_periodic.push_back({
        lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x40U, 0x07U, 0x01U}},
    });
    r.st->reads_on_periodic.push_back(make_d0_a1());

    const auto res = r.tp->channel_setup();
    REQUIRE(res.ok());
    CHECK(res.value().rx == 0x300U);
    CHECK(res.value().tx == 0x740U);

    const std::vector<std::string> expected_events = {
        "start_periodic:1",
        "stop_periodic:1",
        "write_a0",
        "start_periodic:2",
        "stop_periodic:2",
        "write_a0",
    };
    CHECK(r.st->events == expected_events);

    // No host 0xC0 write occurred because periodic was armed on both attempts.
    const bool host_c0 = std::any_of(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
        return f.can_id == kBroadcastId;
    });
    CHECK(!host_c0);
}

TEST_CASE("OpenPortTp20 MED9_OPENPORT_NO_PERIODIC disables on-chip periodic 0xC0") {
    EnvGuard no_per("MED9_OPENPORT_NO_PERIODIC");
    no_per.set("1");

    Rig r(make_d0_a1());
    r.st->support_periodic = true;
    const auto res = r.tp->channel_setup();
    REQUIRE(res.ok());
    const bool started_periodic = std::any_of(r.st->events.begin(), r.st->events.end(), [](const std::string& e) {
        return e.rfind("start_periodic:", 0U) == 0U;
    });
    CHECK(!started_periodic);
    const bool sent_c0 = std::any_of(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
        return f.can_id == kBroadcastId && f.data.size() == 7U && f.data[1] == kOpSetup;
    });
    CHECK(sent_c0);
}

TEST_CASE("OpenPortTp20 host mode reads past foreign bus traffic to 0xD0 with one 0xC0") {
    std::vector<lp::CanFrame> reads = {
        lp::CanFrame{0x280U, {0x11U, 0x22U, 0x33U}},
        lp::CanFrame{0x288U, {0x44U, 0x55U, 0x66U}},
        lp::CanFrame{0x480U, {0x77U, 0x88U, 0x99U}},
    };
    const auto d0_a1 = make_d0_a1();
    reads.insert(reads.end(), d0_a1.begin(), d0_a1.end());

    Rig r(std::move(reads));
    const auto res = r.tp->channel_setup();
    REQUIRE(res.ok());

    const auto c0_count = std::count_if(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
        return f.can_id == kBroadcastId && f.data.size() >= 2U && f.data[1] == kOpSetup;
    });
    CHECK(c0_count == 1);
}

TEST_CASE("OpenPortTp20 bring-up timeout reports no-0xD0 or passive failure_listen trace") {
    {
        Rig r;
        const auto res = r.tp->channel_setup();
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Link);
        CHECK(res.error().message.find("no 0xD0") != std::string::npos);
    }
    {
        // Saw 0xD0 but ECU never sent 0xA1; passive listen sees one TX echo + one real frame.
        Rig r({lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x40U, 0x07U, 0x01U}}});
        r.st->raw_reads.push_back(lp::RawCanFrame{0x740U, {0xA0U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU}, false});
        r.st->raw_reads.push_back(lp::RawCanFrame{0x280U, {0xAAU, 0xBBU}, false});
        const auto res = r.tp->channel_setup();
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Link);
        CHECK(res.error().message.find("RAW 0xD0") != std::string::npos);
        CHECK(res.error().message.find("0x280:[AA BB]") != std::string::npos);
    }
}

TEST_CASE("OpenPortTp20 apply_params honors 0.5 ms T3, floors sub-0.5 ms and zero, resets 0xFF") {
    Rig r;
    const std::array<std::uint8_t, 6> p_half_ms = {kOpParamResp, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU};
    lp::OpenPortTestAccess::apply_params(*r.tp, p_half_ms);
    CHECK(lp::OpenPortTestAccess::block_size(*r.tp) == 0x0FU);
    CHECK(lp::OpenPortTestAccess::t3_gap(*r.tp) == doctest::Approx(0.0005));

    const std::array<std::uint8_t, 6> p_sub_floor = {kOpParamResp, 0x0FU, 0xCAU, 0xFFU, 0x01U, 0xFFU};
    lp::OpenPortTestAccess::apply_params(*r.tp, p_sub_floor);
    CHECK(lp::OpenPortTestAccess::t3_gap(*r.tp) == doctest::Approx(0.0005));

    lp::OpenPortTestAccess::set_t3_gap(*r.tp, 0.010);
    const std::array<std::uint8_t, 6> p_zero = {kOpParamResp, 0x0FU, 0xCAU, 0xFFU, 0x40U, 0xFFU};
    lp::OpenPortTestAccess::apply_params(*r.tp, p_zero);
    CHECK(lp::OpenPortTestAccess::t3_gap(*r.tp) == doctest::Approx(0.0005));

    const std::array<std::uint8_t, 6> p_off = {kOpParamResp, 0x00U, 0xCAU, 0xFFU, 0xFFU, 0xFFU};
    lp::OpenPortTestAccess::apply_params(*r.tp, p_off);
    CHECK(lp::OpenPortTestAccess::block_size(*r.tp) == 0x0FU);
    CHECK(lp::OpenPortTestAccess::t3_gap(*r.tp) == doctest::Approx(0.005));
}

TEST_CASE("OpenPortTp20 send single-block and multi-block wraps seq past 0xF") {
    {
        Rig r({lp::CanFrame{0x300U, {hdr(kDataLastAck, 0U), 0x00U, 0x01U, 0x7EU}}});
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        const std::array<std::uint8_t, 1> req = {0x3EU};
        CHECK(r.tp->send(req) == med9::Bytes{0x7EU});
        REQUIRE(!r.st->writes.empty());
        CHECK(r.st->writes.at(0) == lp::CanFrame{0x740U, {hdr(kDataLastAck, 0U), 0x00U, 0x01U, 0x3EU}});
    }
    {
        // 115 KWP bytes -> 117 wire bytes -> 17 chunks: block1 = 15 (op0 seq14), block2 = 2 (seq15, op1 seq0).
        Rig r({lp::CanFrame{0x300U, {hdr(kDataLastAck, 0U), 0x00U, 0x01U, 0x7EU}}});
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U, 0x0FU);
        const med9::Bytes req(115U, 0xABU);
        CHECK(r.tp->send(req) == med9::Bytes{0x7EU});
        REQUIRE(r.st->writes.size() >= 17U);
        CHECK(r.st->writes.at(0).data.at(0) == hdr(kDataMore, 0U));
        CHECK(r.st->writes.at(14).data.at(0) == hdr(kDataBlockLast, 14U));
        CHECK(r.st->writes.at(15).data.at(0) == hdr(kDataMore, 15U));
        CHECK(r.st->writes.at(16).data.at(0) == hdr(kDataLastAck, 0U));
    }
}

TEST_CASE("OpenPortTp20 failed data write stops immediately without resending") {
    Rig r;
    lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
    r.st->fail_writes = true;
    const std::array<std::uint8_t, 8> req = {0x31U, 0xC4U, 0x1CU, 0x00U, 0x00U, 0x1EU, 0xFFU, 0xFFU};
    const double t0 = r.clock.now_sec();
    CHECK(r.tp->send(req).empty());
    CHECK(r.st->writes.size() == 1U);
    CHECK(r.clock.now_sec() - t0 < 0.5);
}

TEST_CASE("OpenPortTp20 recv reassembles multiframe, drops out-of-order, handles 80 LL padding and truncation") {
    {
        const med9::Bytes kwp = {0x61U, 0xAAU, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U};
        Rig r({
            lp::CanFrame{0x300U, {hdr(kDataMore, 0U), 0x00U, 0x0BU, 0x61U, 0xAAU, 1U, 2U, 3U}},
            lp::CanFrame{0x300U, {hdr(kDataMore, 5U), 0xEEU}}, // Out-of-order seq5 -> dropped.
            lp::CanFrame{0x300U, {hdr(kDataLastAck, 1U), 4U, 5U, 6U, 7U, 8U, 9U}},
        });
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        CHECK(r.tp->recv() == kwp);
    }
    {
        // Truncated reply clamps safely without throwing or panicking.
        Rig r({lp::CanFrame{0x300U, {hdr(kDataLastAck, 0U), 0x00U, 0x05U, 0x61U, 0x9CU}}});
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        CHECK(r.tp->recv() == med9::Bytes{0x61U, 0x9CU});
    }
    {
        // Zero-padded `80 LL` responsePending returns exact LL bytes and does not trigger truncation warning.
        const std::array<std::uint8_t, 5> pending = {0x80U, 0x03U, 0x7FU, 0x10U, 0x78U};
        const std::array<std::uint8_t, 7> pending_padded = {0x80U, 0x03U, 0x7FU, 0x10U, 0x78U, 0x00U, 0x00U};
        const std::array<std::uint8_t, 4> real_short = {0x00U, 0x05U, 0x61U, 0x9CU};
        const std::array<std::uint8_t, 4> bad_80 = {0x80U, 0x06U, 0x7FU, 0x10U};
        CHECK(!lp::OpenPortTestAccess::is_truncated_reply(pending));
        CHECK(!lp::OpenPortTestAccess::is_truncated_reply(pending_padded));
        CHECK(lp::OpenPortTestAccess::is_truncated_reply(real_short));
        CHECK(lp::OpenPortTestAccess::is_truncated_reply(bad_80));

        Rig r({lp::CanFrame{0x300U, {hdr(kDataLastAck, 0U), 0x80U, 0x03U, 0x7FU, 0x10U, 0x78U, 0x00U, 0x00U}}});
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        CHECK(r.tp->recv() == med9::Bytes{0x7FU, 0x10U, 0x78U});
    }
}

TEST_CASE("OpenPortTp20 recv answers 0xA3 probe and bails fast on 0xA8/0xA4 disconnect") {
    {
        Rig r({
            lp::CanFrame{0x300U, {kOpChanTest}},
            lp::CanFrame{0x300U, {hdr(kDataLastAck, 0U), 0x00U, 0x01U, 0x7EU}},
        });
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        CHECK(r.tp->recv() == med9::Bytes{0x7EU});
        const bool echoed_a3 = std::any_of(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
            return f.can_id == 0x740U && f.data == med9::Bytes{kOpChanTest};
        });
        CHECK(echoed_a3);
    }
    for (const std::uint8_t op : {kOpDisconnect, kOpBreak}) {
        Rig r({lp::CanFrame{0x300U, {op}}});
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        const double t0 = r.clock.now_sec();
        CHECK(r.tp->recv().empty());
        CHECK(r.clock.now_sec() - t0 < 0.1);
    }
}

TEST_CASE("OpenPortTp20 ACK wait handles 0xA3 probe, 0x9 not-ready, hard cap, and 0xA8 disconnect") {
    {
        // 0xA3 probe -> 0x9 not-ready -> 0xB ready -> reply.
        Rig r({
            lp::CanFrame{0x300U, {kOpChanTest}},
            lp::CanFrame{0x300U, {static_cast<std::uint8_t>((kAckNotReady << 4U) | 1U)}},
            lp::CanFrame{0x300U, {static_cast<std::uint8_t>((kAckReady << 4U) | 1U)}},
            lp::CanFrame{0x300U, {hdr(kDataLastAck, 0U), 0x00U, 0x01U, 0x7EU}},
        });
        r.st->auto_ack = false;
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        const std::array<std::uint8_t, 1> req = {0x3EU};
        CHECK(r.tp->send(req) == med9::Bytes{0x7EU});
        const bool answered_a3 = std::any_of(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
            return f.can_id == 0x740U && f.data == med9::Bytes{kOpChanTest};
        });
        CHECK(answered_a3);
    }
    {
        // Endless 0x9 not-ready hits ack_hard_cap_s and gives up without resending.
        Rig r;
        r.st->auto_ack = false;
        r.st->endless = lp::CanFrame{0x300U, {static_cast<std::uint8_t>((kAckNotReady << 4U) | 1U)}};
        r.st->endless_limit = 400U;
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        lp::OpenPortTestAccess::set_ack_hard_cap(*r.tp, 0.2);

        const double t0 = r.clock.now_sec();
        const std::array<std::uint8_t, 1> req = {0x3EU};
        CHECK(r.tp->send(req).empty());
        CHECK(r.clock.now_sec() - t0 < 1.0);
        CHECK(r.st->writes.size() == 1U); // GiveUp does not retry the block.
    }
    {
        // Disconnect during ACK wait gives up immediately without retrying.
        Rig r({lp::CanFrame{0x300U, {kOpDisconnect}}});
        r.st->auto_ack = false;
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        const std::array<std::uint8_t, 1> req = {0x3EU};
        CHECK(r.tp->send(req).empty());
        CHECK(r.st->writes.size() == 1U);
    }
}

TEST_CASE("OpenPortTp20 fast_poll emits 0xA3 keep-alives during idle recv and ACK wait") {
    {
        Rig r;
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        r.tp->set_fast_poll(true);
        CHECK(r.tp->recv().empty());
        const auto ka_count = std::count_if(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
            return f.can_id == 0x740U && f.data == med9::Bytes{kOpChanTest};
        });
        CHECK(ka_count >= 1);
    }
    {
        Rig r;
        r.st->auto_ack = false;
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        r.tp->set_fast_poll(true);
        const std::array<std::uint8_t, 1> req = {0x3EU};
        CHECK(r.tp->send(req).empty());
        const auto ka_count = std::count_if(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
            return f.can_id == 0x740U && f.data == med9::Bytes{kOpChanTest};
        });
        CHECK(ka_count >= 1);
    }
}

TEST_CASE("OpenPortTp20 re-sent last RX frame is re-ACKed with same sequence and dropped") {
    const lp::CanFrame first{0x300U, {hdr(kDataLastAck, 0U), 0x00U, 0x01U, 0x7EU}};
    const lp::CanFrame next{0x300U, {hdr(kDataLastAck, 1U), 0x00U, 0x01U, 0x55U}};
    Rig r({first, first, next});
    lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);

    CHECK(r.tp->recv() == med9::Bytes{0x7EU});
    CHECK(r.tp->recv() == med9::Bytes{0x55U});

    med9::Bytes acks;
    for (const auto& w : r.st->writes) {
        if (w.can_id == 0x740U && w.data.size() == 1U && (w.data[0] >> 4U) == kAckReady) {
            acks.push_back(w.data[0]);
        }
    }
    CHECK(acks == med9::Bytes{0xB1U, 0xB1U, 0xB2U});
}

TEST_CASE("OpenPortTp20 never transmits before channel lock and forgets channel on close") {
    Rig r(make_d0_a1(), 12000U);
    CHECK(r.tp->read_voltage() == med9::VoltageReading::from_millivolts(12000U));
    const std::array<std::uint8_t, 2> meas = {0x21U, 0x01U};
    CHECK(r.tp->send(meas).empty());
    r.tp->keep_alive();
    CHECK(r.tp->recv().empty());
    CHECK(r.st->writes.empty());

    REQUIRE(r.tp->channel_setup().ok());
    r.tp->close();
    lp::OpenPortTestAccess::inject_port(*r.tp, std::make_unique<MockJ2534Port>(r.st));
    CHECK(r.tp->read_voltage() == med9::VoltageReading::from_millivolts(12000U));
    CHECK(r.tp->send(meas).empty());
    r.tp->close();

    const auto a8_count = std::count_if(r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
        return f.data == med9::Bytes{kOpDisconnect};
    });
    CHECK(a8_count == 1);
}

TEST_CASE("OpenPortTp20 dead device ends send, recv, setup immediately and drops handle on READ_VBATT") {
    {
        Rig r;
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        r.st->dead = true;
        const double t0 = r.clock.now_sec();
        const std::array<std::uint8_t, 1> req = {0x3EU};
        CHECK(r.tp->send(req).empty());
        CHECK(r.tp->recv().empty());
        CHECK(r.clock.now_sec() - t0 < 0.2);

        const double t1 = r.clock.now_sec();
        const auto setup_res = r.tp->channel_setup();
        CHECK(!setup_res.ok());
        CHECK(setup_res.error().kind == med9::ErrorKind::DeviceOpen);
        CHECK(r.clock.now_sec() - t1 < 0.2);
        CHECK(!lp::OpenPortTestAccess::has_port(*r.tp));
    }
    {
        Rig r({}, 12000U);
        r.st->dead = true;
        const auto v = r.tp->read_voltage();
        CHECK(v.kind == med9::VoltageKind::ReadFailed);
        CHECK(!lp::OpenPortTestAccess::has_port(*r.tp));
    }
}

TEST_CASE("OpenPortTp20 read_voltage maps millivolts, zero, ordinary ReadFailed, and missing-DLL Unavailable") {
    {
        Rig r({}, 12345U);
        CHECK(r.tp->read_voltage() == med9::VoltageReading::from_millivolts(12345U));
        r.st->vbatt = 0U;
        CHECK(r.tp->read_voltage() == med9::VoltageReading::from_millivolts(0U));
        r.st->vbatt = med9::Error::link("mock: transient ioctl error");
        const auto failed = r.tp->read_voltage();
        CHECK(failed.kind == med9::VoltageKind::ReadFailed);
        // Ordinary read failure keeps the open handle (does not reload the DLL every 1.5s tick).
        CHECK(lp::OpenPortTestAccess::has_port(*r.tp));
    }
    {
        med9::OpenPortTp20 missing_dll(R"(C:\does\not\exist\op20pt32.dll)");
        const auto v = missing_dll.read_voltage();
        CHECK(v.kind == med9::VoltageKind::Unavailable);
    }
}

TEST_CASE("OpenPortTp20 abort_flag cancels channel_setup, wait_ack, and recv promptly") {
    {
        // Abort triggered mid-setup in host mode stops promptly instead of waiting 12s.
        Rig r;
        std::atomic<bool> abort_flag{false};
        int reads_seen = 0;
        r.st->on_read_hook = [&](std::uint32_t timeout_ms) {
            CHECK(timeout_ms <= 20U);
            if (++reads_seen >= 2) {
                abort_flag.store(true, std::memory_order_release);
            }
        };
        r.tp->set_abort_flag(&abort_flag);

        const double t0 = r.clock.now_sec();
        const auto res = r.tp->channel_setup();
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Aborted);
        CHECK(r.clock.now_sec() - t0 < 0.1);
        CHECK(lp::OpenPortTestAccess::has_port(*r.tp));
    }
    {
        // Abort triggered in periodic mode stops periodic 0xC0 before returning Aborted.
        EnvGuard no_per("MED9_OPENPORT_NO_PERIODIC");
        no_per.set("");
        Rig r;
        r.st->support_periodic = true;
        std::atomic<bool> abort_flag{false};
        r.st->on_read_hook = [&](std::uint32_t /*timeout_ms*/) {
            abort_flag.store(true, std::memory_order_release);
        };
        r.tp->set_abort_flag(&abort_flag);

        const double t0 = r.clock.now_sec();
        const auto res = r.tp->channel_setup();
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Aborted);
        CHECK(r.clock.now_sec() - t0 < 0.1);
        CHECK(r.st->events == std::vector<std::string>{"start_periodic:1", "stop_periodic:1"});
    }
    {
        // Abort triggered while waiting for TX ACK returns immediately without resending.
        Rig r;
        r.st->auto_ack = false;
        r.st->ignore_stale_drain = false;
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        std::atomic<bool> abort_flag{false};
        r.st->on_read_hook = [&](std::uint32_t timeout_ms) {
            CHECK(timeout_ms <= 20U);
            abort_flag.store(true, std::memory_order_release);
        };
        r.tp->set_abort_flag(&abort_flag);

        const double t0 = r.clock.now_sec();
        const std::array<std::uint8_t, 1> req = {0x3EU};
        CHECK(r.tp->send(req).empty());
        CHECK(r.clock.now_sec() - t0 < 0.05);
        CHECK(r.st->writes.size() == 1U);
    }
    {
        // Abort triggered during silent recv returns promptly instead of stalling 5s.
        Rig r;
        r.st->ignore_stale_drain = false;
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        std::atomic<bool> abort_flag{false};
        r.st->on_read_hook = [&](std::uint32_t timeout_ms) {
            CHECK(timeout_ms <= 20U);
            abort_flag.store(true, std::memory_order_release);
        };
        r.tp->set_abort_flag(&abort_flag);

        const double t0 = r.clock.now_sec();
        CHECK(r.tp->recv().empty());
        CHECK(r.clock.now_sec() - t0 < 0.05);
    }
    {
        // Abort triggered during negotiate_params (after 0xD0 arrived) stops promptly without retrying 12s.
        Rig r({lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x40U, 0x07U, 0x01U}}});
        std::atomic<bool> abort_flag{false};
        r.st->write_error_hook = [&](std::uint32_t can_id, std::span<const std::uint8_t> data)
            -> std::optional<med9::Error> {
            if (can_id == 0x740U && !data.empty() && data[0] == kOpParamReq) {
                abort_flag.store(true, std::memory_order_release);
            }
            return std::nullopt;
        };
        r.tp->set_abort_flag(&abort_flag);

        const double t0 = r.clock.now_sec();
        const auto res = r.tp->channel_setup();
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Aborted);
        CHECK(r.clock.now_sec() - t0 < 0.05);
    }
}

TEST_CASE("OpenPortTp20 channel_setup preserves ErrorKind::DeviceOpen from write_can and read_can") {
    {
        // write_can DeviceOpen on 0xC0 closes port and preserves DeviceOpen.
        Rig r;
        r.st->write_error_hook = [](std::uint32_t /*can_id*/, std::span<const std::uint8_t> /*data*/) {
            return med9::Error::device_open("mock: cable unplugged on write");
        };
        const auto res = r.tp->channel_setup();
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::DeviceOpen);
        CHECK(!lp::OpenPortTestAccess::has_port(*r.tp));
    }
    {
        // read_can DeviceOpen inside read_setup_reply (after stale drain passed) preserves DeviceOpen.
        Rig r;
        r.st->write_error_hook = [&](std::uint32_t can_id, std::span<const std::uint8_t> /*data*/)
            -> std::optional<med9::Error> {
            if (can_id == kBroadcastId) {
                r.st->dead = true; // Die right after 0xC0 so read_setup_reply hits DeviceOpen.
            }
            return std::nullopt;
        };
        const auto res = r.tp->channel_setup();
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::DeviceOpen);
        CHECK(!lp::OpenPortTestAccess::has_port(*r.tp));
    }
}

TEST_CASE("OpenPortTp20 clamps negotiated block_size to 15 to avoid 4-bit sequence wrap") {
    for (const std::uint8_t advertised_bs : {std::uint8_t{16U}, std::uint8_t{20U}, std::uint8_t{0xFFU}}) {
        Rig r({
            lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x40U, 0x07U, 0x01U}},
            lp::CanFrame{0x300U, {kOpParamResp, advertised_bs, 0xCAU, 0xFFU, 0x05U, 0xFFU}},
            lp::CanFrame{0x300U, {hdr(kDataLastAck, 0U), 0x00U, 0x01U, 0x7EU}},
        });
        const auto ch = r.tp->channel_setup();
        REQUIRE(ch.ok());
        CHECK(lp::OpenPortTestAccess::block_size(*r.tp) == 0x0FU);

        r.st->writes.clear();
        // 140 KWP bytes -> 142 wire bytes -> 21 frames: block 1 must be 15 frames (seq 0..14), block 2 = 6 frames.
        const med9::Bytes req(140U, 0x5AU);
        CHECK(r.tp->send(req) == med9::Bytes{0x7EU});

        std::vector<std::uint8_t> data_hdrs;
        for (const auto& w : r.st->writes) {
            if (w.can_id == 0x740U && !w.data.empty() && (w.data[0] >> 4U) <= 0x03U) {
                data_hdrs.push_back(w.data[0]);
            }
        }
        REQUIRE(data_hdrs.size() == 21U);
        CHECK(data_hdrs.at(0) == hdr(kDataMore, 0U));
        CHECK(data_hdrs.at(14) == hdr(kDataBlockLast, 14U));
        CHECK(data_hdrs.at(15) == hdr(kDataMore, 15U));
        CHECK(data_hdrs.at(16) == hdr(kDataMore, 0U));
        CHECK(data_hdrs.at(20) == hdr(kDataLastAck, 4U));
    }
}

TEST_CASE("OpenPortTp20 mid-message retransmitted kTpDataBlockLast triggers resend_ack and completes reply") {
    // 15 frames in block 1 (seq 0..14, ending with 0x0E), followed by simulated lost 0xBF ACK
    // where ECU retransmits 0x0E, followed by block 2 (seq 15, 0x1F).
    const med9::Bytes kwp_body(106U, 0x42U); // 2 + 106 = 108 bytes -> 15*7 + 3 = 16 frames.
    med9::Bytes wire;
    wire.push_back(0x00U);
    wire.push_back(static_cast<std::uint8_t>(kwp_body.size()));
    wire.insert(wire.end(), kwp_body.begin(), kwp_body.end());

    std::vector<lp::CanFrame> frames;
    lp::CanFrame block1_last{0x300U, {}};
    for (std::size_t idx = 0; idx < 16U; ++idx) {
        const std::size_t off = idx * 7U;
        const std::size_t len = std::min<std::size_t>(7U, wire.size() - off);
        std::uint8_t op = kDataMore;
        if (idx == 14U) {
            op = kDataBlockLast;
        } else if (idx == 15U) {
            op = kDataLastAck;
        }
        med9::Bytes data;
        data.push_back(hdr(op, static_cast<std::uint8_t>(idx & 0x0FU)));
        data.insert(
            data.end(),
            wire.begin() + static_cast<std::ptrdiff_t>(off),
            wire.begin() + static_cast<std::ptrdiff_t>(off + len));
        lp::CanFrame f{0x300U, std::move(data)};
        if (idx == 14U) {
            block1_last = f;
        }
        frames.push_back(std::move(f));
        if (idx == 14U) {
            // Retransmit block-1 last frame as if our first 0xBF ACK was lost on CAN.
            frames.push_back(block1_last);
        }
    }

    Rig r(std::move(frames));
    lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);

    const auto reply = r.tp->recv();
    CHECK(reply == kwp_body);

    med9::Bytes acks;
    for (const auto& w : r.st->writes) {
        if (w.can_id == 0x740U && w.data.size() == 1U && (w.data[0] >> 4U) == kAckReady) {
            acks.push_back(w.data[0]);
        }
    }
    // 0xBF sent after first 0x0E, re-sent after duplicate 0x0E, then 0xB0 after 0x1F.
    CHECK(acks == med9::Bytes{0xBFU, 0xBFU, 0xB0U});
}

TEST_CASE("OpenPortTp20 unfinished kTpDataMore timeout does not poison dedup and stale 2-frame reply is rejected") {
    {
        // Case A: Frame 0 (kDataMore, seq 0) times out before Frame 1; next recv gets full retransmit f0+f1.
        const lp::CanFrame f0{0x300U, {hdr(kDataMore, 0U), 0x00U, 0x09U, 0x61U, 0x01U, 1U, 2U, 3U}};
        const lp::CanFrame f1{0x300U, {hdr(kDataLastAck, 1U), 4U, 5U, 6U, 7U}};
        Rig r({f0});
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);

        CHECK(r.tp->recv().empty()); // Times out waiting for f1; must not cache f0 or advance rx_seq.

        r.st->reads.push_back(f0);
        r.st->reads.push_back(f1);
        const auto reply = r.tp->recv();
        CHECK(reply == med9::Bytes{0x61U, 0x01U, 1U, 2U, 3U, 4U, 5U, 6U, 7U});
    }
    {
        // Case B: 2-frame Reply 1 (seq 0, seq 1) ACK 0xB2 lost -> ECU retransmits f0+f1 before Reply 2 (seq 2).
        const lp::CanFrame r1_f0{0x300U, {hdr(kDataMore, 0U), 0x00U, 0x08U, 0x61U, 0x01U, 1U, 2U, 3U}};
        const lp::CanFrame r1_f1{0x300U, {hdr(kDataLastAck, 1U), 4U, 5U, 6U}};
        const lp::CanFrame r2{0x300U, {hdr(kDataLastAck, 2U), 0x00U, 0x01U, 0x7EU}};
        Rig r({r1_f0, r1_f1, r1_f0, r1_f1, r2});
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);

        CHECK(r.tp->recv() == med9::Bytes{0x61U, 0x01U, 1U, 2U, 3U, 4U, 5U, 6U});
        CHECK(r.tp->recv() == med9::Bytes{0x7EU});

        med9::Bytes acks;
        for (const auto& w : r.st->writes) {
            if (w.can_id == 0x740U && w.data.size() == 1U && (w.data[0] >> 4U) == kAckReady) {
                acks.push_back(w.data[0]);
            }
        }
        CHECK(acks == med9::Bytes{0xB2U, 0xB2U, 0xB3U});
    }
}

TEST_CASE("OpenPortTp20 ECU 0xA8 Disconnect and 0xA4 Break clear tp20_ready and prevent dead-channel TX") {
    for (const std::uint8_t op : {kOpDisconnect, kOpBreak}) {
        // Disconnect during recv clears channel state.
        Rig r({lp::CanFrame{0x300U, {op}}});
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        CHECK(r.tp->recv().empty());

        const double t0 = r.clock.now_sec();
        const std::array<std::uint8_t, 1> req = {0x3EU};
        CHECK(r.tp->send(req).empty());
        CHECK(r.tp->recv().empty());
        r.tp->keep_alive();
        CHECK(r.st->writes.empty());
        CHECK(r.clock.now_sec() - t0 < 0.01);
    }
    {
        // Disconnect during ACK wait clears channel state and subsequent send does not transmit or stall.
        Rig r({lp::CanFrame{0x300U, {kOpDisconnect}}});
        r.st->auto_ack = false;
        lp::OpenPortTestAccess::set_locked_channel(*r.tp, 0x300U, 0x740U);
        const std::array<std::uint8_t, 1> req = {0x3EU};
        CHECK(r.tp->send(req).empty());
        REQUIRE(r.st->writes.size() == 1U);

        const double t0 = r.clock.now_sec();
        CHECK(r.tp->send(req).empty());
        CHECK(r.st->writes.size() == 1U);
        CHECK(r.clock.now_sec() - t0 < 0.01);
    }
}

TEST_CASE("OpenPortTp20 channel_setup rejects invalid 0xD0 CAN IDs and failed reversed 0xA1 writes") {
    {
        // Invalid 0xD0 cases: tx_id == 0, rx_id == 0, tx_id > 0x7FF, rx_id > 0x7FF, tx_id == rx_id.
        const std::vector<lp::CanFrame> bad_d0s = {
            lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x00U, 0x00U, 0x01U}}, // tx=0x000
            lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x10U, 0x40U, 0x07U, 0x01U}}, // rx=0x000
            lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x40U, 0x08U, 0x01U}}, // tx=0x840 > 0x7FF
            lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x19U, 0x40U, 0x07U, 0x01U}}, // rx=0x900 > 0x7FF
            lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x00U, 0x03U, 0x01U}}, // rx==tx==0x300
        };
        for (const auto& bad : bad_d0s) {
            Rig r({bad});
            const auto res = r.tp->channel_setup();
            REQUIRE(!res.ok());
            CHECK(res.error().kind == med9::ErrorKind::Link);
            const bool sent_non_broadcast = std::any_of(
                r.st->writes.begin(), r.st->writes.end(), [](const lp::CanFrame& f) {
                    return f.can_id != kBroadcastId;
                });
            CHECK(!sent_non_broadcast);
        }
    }
    {
        // Reversed 0xA0 where 0xA1 reply write_can fails with DeviceOpen must fail with DeviceOpen and close port.
        Rig r({
            lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x40U, 0x07U, 0x01U}},
            lp::CanFrame{0x300U, {kOpParamReq, 0x0FU, 0xC1U, 0xFFU, 0x41U, 0xFFU}},
        });
        r.st->write_error_hook = [](std::uint32_t can_id, std::span<const std::uint8_t> data)
            -> std::optional<med9::Error> {
            if (can_id == 0x740U && !data.empty() && data[0] == kOpParamResp) {
                return med9::Error::device_open("mock: cable lost sending 0xA1");
            }
            return std::nullopt;
        };
        const auto res = r.tp->channel_setup();
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::DeviceOpen);
        CHECK(!lp::OpenPortTestAccess::has_port(*r.tp));
    }
    {
        // Reversed 0xA0 where 0xA1 reply write_can fails with Link must fail (never return Ok).
        Rig r({
            lp::CanFrame{0x201U, {0x01U, kOpSetupOk, 0x00U, 0x13U, 0x40U, 0x07U, 0x01U}},
            lp::CanFrame{0x300U, {kOpParamReq, 0x0FU, 0xC1U, 0xFFU, 0x41U, 0xFFU}},
        });
        r.st->write_error_hook = [](std::uint32_t can_id, std::span<const std::uint8_t> data)
            -> std::optional<med9::Error> {
            if (can_id == 0x740U && !data.empty() && data[0] == kOpParamResp) {
                return med9::Error::link("mock: transient 0xA1 write failure");
            }
            return std::nullopt;
        };
        const auto res = r.tp->channel_setup();
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Link);
    }
}
