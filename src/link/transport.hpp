#pragma once

#include "result.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace med9 {

using Bytes = std::vector<std::uint8_t>;

// Negotiated VW TP2.0 CAN IDs + a generation counter proving a fresh channel was built.
struct ChannelInfo {
    std::uint32_t tx = 0;
    std::uint32_t rx = 0;
    std::uint32_t generation = 0;

    [[nodiscard]] friend bool operator==(const ChannelInfo&, const ChannelInfo&) = default;
};

// One OBD-line voltage read (J2534 READ_VBATT on OpenPort 2.0).
// Write pre-checks and the UI readout both act on it:
// - Millivolts(>0): passes write gate.
// - Millivolts(0):  blocks write (NoVoltage).
// - Unavailable:    allowed at idle / transport with no voltmeter; UI shows "—".
// - ReadFailed:     blocks write (VoltageReadFailed); UI shows "Read failed".
enum class VoltageKind {
    Millivolts,
    Unavailable,
    ReadFailed,
};

struct VoltageReading {
    VoltageKind kind = VoltageKind::Unavailable;
    std::uint32_t millivolts = 0;
    std::string detail;

    [[nodiscard]] static VoltageReading from_millivolts(std::uint32_t mv) {
        return VoltageReading{VoltageKind::Millivolts, mv, {}};
    }

    [[nodiscard]] static VoltageReading unavailable(std::string reason = {}) {
        return VoltageReading{VoltageKind::Unavailable, 0, std::move(reason)};
    }

    [[nodiscard]] static VoltageReading read_failed(std::string reason) {
        return VoltageReading{VoltageKind::ReadFailed, 0, std::move(reason)};
    }

    [[nodiscard]] bool allows_write() const noexcept {
        switch (kind) {
            case VoltageKind::Millivolts:
                return millivolts > 0;
            case VoltageKind::Unavailable:
                return true;
            case VoltageKind::ReadFailed:
                return false;
        }
        return false;
    }

    [[nodiscard]] friend bool operator==(const VoltageReading&, const VoltageReading&) = default;
};

// Polymorphic transport interface for a reconnectable KWP2000-over-TP2.0 link.
// Production: OpenPortTp20. Tests: FirmwareEcu (+ FrameTap).
class Transport {
public:
    virtual ~Transport() = default;
    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;
    Transport(Transport&&) = delete;
    Transport& operator=(Transport&&) = delete;

    // (Re)open a TP2.0 channel. Returns ErrorKind::DeviceOpen (fatal, no retry)
    // or ErrorKind::Link (channel setup failed, reconnect loop may retry).
    virtual Result<ChannelInfo> channel_setup() = 0;

    // Send one KWP2000 message; returns reply bytes or empty on a dropped channel.
    virtual Bytes send(std::span<const std::uint8_t> kwp_msg) = 0;

    // Read the next response frame without sending (for KWP 0x78 responsePending).
    virtual Bytes recv() = 0;

    // Optional keep-alive (0xA3 channel test).
    virtual void keep_alive() = 0;

    // Toggle ~0.9s poll budget + 0.4s 0xA3 keep-alive for long flash routine polls.
    virtual void set_fast_poll(bool on) = 0;

    // Optional cooperative cancellation flag polled during setup, TX, and RX loops.
    virtual void set_abort_flag(const std::atomic<bool>* /*flag*/) noexcept {}

    // Read OBD-line voltage (J2534 READ_VBATT).
    virtual VoltageReading read_voltage() = 0;

    // Tear down any active TP2.0 channel without closing an open adapter handle.
    // Defaults to close() for test doubles that have no separate adapter handle.
    virtual void reset_channel() noexcept { close(); }

    // True when the underlying adapter handle was lost on the last data-path operation.
    // Cleared on channel_setup(), reset_channel(), and close().
    [[nodiscard]] virtual bool device_lost() const noexcept { return false; }

    // Release interface / J2534 handles.
    virtual void close() noexcept = 0;

protected:
    Transport() = default;
};

// Monotonic clock interface for timestamps and sleeps.
// Production: SteadyClock. Tests: VirtualClock.
class Clock {
public:
    virtual ~Clock() = default;
    Clock(const Clock&) = delete;
    Clock& operator=(const Clock&) = delete;
    Clock(Clock&&) = delete;
    Clock& operator=(Clock&&) = delete;

    [[nodiscard]] virtual double now_sec() const = 0;
    virtual void sleep_sec(double secs) = 0;

protected:
    Clock() = default;
};

class SteadyClock final : public Clock {
public:
    SteadyClock();
    [[nodiscard]] double now_sec() const override;
    void sleep_sec(double secs) override;

    // Clamps finite positive durations below steady_clock::duration::max() so conversion never overflows.
    [[nodiscard]] static std::chrono::steady_clock::duration clamp_sleep_duration(double secs) noexcept;

private:
    std::chrono::steady_clock::time_point origin_;
};

} // namespace med9
