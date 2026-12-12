#pragma once

#include "link.hpp"
#include "result.hpp"
#include "transport.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace med9::link_private {

// Content-based echo backstop ring size (covers a burst; TP2.0 tester-TX and ECU-TX IDs always differ).
inline constexpr std::size_t kEchoRingSize = 16U;

struct CanFrame {
    std::uint32_t can_id = 0U;
    Bytes data;

    [[nodiscard]] friend bool operator==(const CanFrame&, const CanFrame&) = default;
};

struct RawCanFrame {
    std::uint32_t can_id = 0U;
    Bytes data;
    bool is_tx_echo = false;

    [[nodiscard]] friend bool operator==(const RawCanFrame&, const RawCanFrame&) = default;
};

// Internal interface over raw CAN adapter calls so Link (VW TP2.0) can be unit-tested offline.
// Error convention: ErrorKind::DeviceOpen means the cable/port is disconnected or gone;
// ErrorKind::Link is any other transient or protocol failure.
class CanPort {
public:
    virtual ~CanPort() = default;
    CanPort(const CanPort&) = delete;
    CanPort& operator=(const CanPort&) = delete;
    CanPort(CanPort&&) = delete;
    CanPort& operator=(CanPort&&) = delete;

    virtual Done write_can(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t timeout_ms) = 0;

    // Ok(nullopt) = no frame this time; Error(DeviceOpen) = cable gone (stop at once).
    virtual Result<std::optional<CanFrame>> read_can(std::uint32_t timeout_ms) = 0;

    // Diagnostic raw read with no echo suppression and without touching the echo ring.
    virtual Result<std::optional<RawCanFrame>> read_raw(std::uint32_t timeout_ms) = 0;

    // Tri-state OBD-line voltage read:
    // - Ok(mv): measured millivolts (including 0 mV = unpowered OBD line)
    // - Ok(nullopt): voltmeter unavailable on this cable
    // - Error(DeviceOpen): cable disconnected
    // - Error(Link): transient read failure on an open cable
    virtual Result<std::optional<std::uint32_t>> read_vbatt() = 0;

    virtual void close() noexcept = 0;

    // Optional on-chip periodic CAN message (used for 5 ms 0xC0 TP2.0 setup broadcast).
    virtual Result<std::uint32_t> start_periodic(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t interval_ms) {
        (void)can_id;
        (void)data;
        (void)interval_ms;
        return Error::link("periodic messages not supported by this transport");
    }

    virtual void stop_periodic(std::uint32_t msg_id) noexcept {
        (void)msg_id;
    }

protected:
    CanPort() = default;
};

struct HostProbe {
    LinkHealth health = LinkHealth::Searching;
    std::string guidance;
    std::vector<CableChoice> choices;
};

struct HostOpenResult {
    std::unique_ptr<CanPort> port;
    std::string label;
    LinkHealth health = LinkHealth::Searching;
    std::string guidance;
    Error error = Error::device_open("No OpenPort 2.0 cable detected.");

    [[nodiscard]] bool ok() const noexcept { return port != nullptr; }
};

// Two-callback host seam for probing and opening raw CAN adapters (real OpenPort 2.0 or test double).
struct LinkHost {
    std::function<HostProbe()> probe;
    std::function<HostOpenResult(std::string_view endpoint_id)> open;
};

[[nodiscard]] LinkHost make_openport_host();

// Removes and returns true if (can_id, data) matches a recently transmitted frame
// (including DLC-8 zero-padded echoes from TxFlags::PadTo8).
[[nodiscard]] bool echo_ring_take(
    std::deque<CanFrame>& ring,
    std::uint32_t can_id,
    std::span<const std::uint8_t> data);

} // namespace med9::link_private
