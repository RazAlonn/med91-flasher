#include "transport.hpp"

#include <doctest/doctest.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>

namespace {

class StubTransport final : public med9::Transport {
public:
    bool fail_device_open = false;
    bool fail_link = false;
    bool fast_poll_state = false;
    int keep_alive_calls = 0;
    int close_calls = 0;
    std::uint32_t generation = 0;
    med9::VoltageReading voltage = med9::VoltageReading::unavailable("stub");

    med9::Result<med9::ChannelInfo> channel_setup() override {
        if (fail_device_open) {
            return med9::Error::device_open("OpenPort not plugged in");
        }
        if (fail_link) {
            return med9::Error::link("TP2.0 0x201 timed out");
        }
        ++generation;
        return med9::ChannelInfo{0x740U, 0x300U, generation};
    }

    med9::Bytes send(std::span<const std::uint8_t> kwp_msg) override {
        return med9::Bytes{kwp_msg.begin(), kwp_msg.end()};
    }

    med9::Bytes recv() override {
        return {0x7FU, 0x36U, 0x78U};
    }

    void keep_alive() override {
        ++keep_alive_calls;
    }

    void set_fast_poll(bool on) override {
        fast_poll_state = on;
    }

    med9::VoltageReading read_voltage() override {
        return voltage;
    }

    void close() noexcept override {
        ++close_calls;
    }
};

class ManualClock final : public med9::Clock {
public:
    double t = 0.0;

    [[nodiscard]] double now_sec() const override {
        return t;
    }

    void sleep_sec(double secs) override {
        if (secs > 0.0) {
            t += secs;
        }
    }
};

} // namespace

TEST_CASE("VoltageReading write rules") {
    CHECK(med9::VoltageReading::from_millivolts(12400).allows_write());
    CHECK(med9::VoltageReading::from_millivolts(1).allows_write());
    CHECK(!med9::VoltageReading::from_millivolts(0).allows_write());
    CHECK(med9::VoltageReading::unavailable("idle").allows_write());
    CHECK(!med9::VoltageReading::read_failed("ERR_FAILED").allows_write());
}

TEST_CASE("Transport distinguishes DeviceOpen vs Link errors and forwards all 7 methods") {
    StubTransport stub;
    med9::Transport& transport = stub;

    stub.fail_device_open = true;
    const auto dev_err = transport.channel_setup();
    REQUIRE(!dev_err.ok());
    CHECK(dev_err.error().kind == med9::ErrorKind::DeviceOpen);

    stub.fail_device_open = false;
    stub.fail_link = true;
    const auto link_err = transport.channel_setup();
    REQUIRE(!link_err.ok());
    CHECK(link_err.error().kind == med9::ErrorKind::Link);

    stub.fail_link = false;
    const auto ch = transport.channel_setup();
    REQUIRE(ch.ok());
    CHECK(ch.value() == med9::ChannelInfo{0x740U, 0x300U, 1U});

    const std::uint8_t req[] = {0x1AU, 0x9BU};
    CHECK(transport.send(req) == med9::Bytes{0x1AU, 0x9BU});
    CHECK(transport.recv() == med9::Bytes{0x7FU, 0x36U, 0x78U});

    transport.keep_alive();
    CHECK(stub.keep_alive_calls == 1);

    transport.set_fast_poll(true);
    CHECK(stub.fast_poll_state);

    std::atomic<bool> abort_flag{false};
    transport.set_abort_flag(&abort_flag);
    transport.set_abort_flag(nullptr);

    stub.voltage = med9::VoltageReading::from_millivolts(12650);
    CHECK(transport.read_voltage() == med9::VoltageReading::from_millivolts(12650));

    transport.close();
    CHECK(stub.close_calls == 1);
}

TEST_CASE("Clock works with manual mock and SteadyClock") {
    ManualClock manual;
    med9::Clock& clk = manual;
    CHECK(clk.now_sec() == doctest::Approx(0.0));
    clk.sleep_sec(0.25);
    CHECK(clk.now_sec() == doctest::Approx(0.25));

    med9::SteadyClock steady;
    const double t0 = steady.now_sec();
    steady.sleep_sec(0.0);
    steady.sleep_sec(-1.0);
    steady.sleep_sec(std::numeric_limits<double>::quiet_NaN());
    steady.sleep_sec(std::numeric_limits<double>::infinity());
    const double t1 = steady.now_sec();
    CHECK(t0 >= 0.0);
    CHECK(t1 >= t0);
}

TEST_CASE("SteadyClock::clamp_sleep_duration rejects non-finite/non-positive and clamps huge finite values") {
    using Dur = std::chrono::steady_clock::duration;
    constexpr Dur kZero = Dur::zero();
    const Dur kMax = std::chrono::duration_cast<Dur>(std::chrono::hours(24));

    CHECK(med9::SteadyClock::clamp_sleep_duration(0.0) == kZero);
    CHECK(med9::SteadyClock::clamp_sleep_duration(-0.0) == kZero);
    CHECK(med9::SteadyClock::clamp_sleep_duration(-5.0) == kZero);
    CHECK(med9::SteadyClock::clamp_sleep_duration(std::numeric_limits<double>::quiet_NaN()) == kZero);
    CHECK(med9::SteadyClock::clamp_sleep_duration(std::numeric_limits<double>::infinity()) == kZero);
    CHECK(med9::SteadyClock::clamp_sleep_duration(-std::numeric_limits<double>::infinity()) == kZero);

    CHECK(med9::SteadyClock::clamp_sleep_duration(0.005) == std::chrono::milliseconds(5));
    CHECK(med9::SteadyClock::clamp_sleep_duration(1.5) == std::chrono::milliseconds(1500));

    // Huge finite durations must clamp cleanly without overflowing steady_clock::duration negative.
    for (const double huge : {86400.0, 9.223372036854776e9, 1.0e12, 1.0e20, std::numeric_limits<double>::max()}) {
        const Dur clamped = med9::SteadyClock::clamp_sleep_duration(huge);
        CHECK(clamped > kZero);
        CHECK(clamped == kMax);
    }
}
