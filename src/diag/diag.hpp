#pragma once

#include "measuring.hpp"
#include "result.hpp"
#include "transport.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace med9::diag {

// KWP2000 diagnostic timing constants (seconds).
inline constexpr double kMeasureDeadlineSec = 0.4;
inline constexpr double kFastTimingDeadlineSec = 2.0;
inline constexpr double kDiagReconnectGapSec = 1.0;
inline constexpr std::uint32_t kDiagReconnectTries = 10U;

// Car-proven permissive timing limits fallback when 83 00 returns a short C3 reply.
inline constexpr std::array<std::uint8_t, 5> kFastTimingFallbackLimits = {
    0x00U, 0xFFU, 0x00U, 0xFFU, 0x00U,
};

struct EcuIdentity {
    std::string bosch_hw;
    std::string bosch_sw;
    std::string vw_sw;
    std::string part_number;
    std::string system_name;
    std::string flash_counter;

    [[nodiscard]] friend bool operator==(const EcuIdentity&, const EcuIdentity&) = default;
};

// Checks that the required offline JSON catalog files exist under data_dir.
[[nodiscard]] Result<std::size_t> verify_catalog_dir(const std::filesystem::path& data_dir);

enum class FastTimingStatus {
    Engaged,
    Unsupported,
};

struct DiagCallbacks {
    std::function<void(std::string_view)> log;
    const std::atomic<bool>* abort_flag = nullptr;
};

// Default-session read-only KWP2000 diagnostic session (no 10 85, no SA2).
// Owns batched 0x21 measuring reads (0.4 s miss deadline, stale-group resync, RAII set_fast_poll)
// and optional KWP2000 AccessTimingParameters (0x83) Fast Timing sticky per channel_generation.
class DiagSession {
public:
    DiagSession(Transport& transport, Clock& clock, DiagCallbacks callbacks = {});

    // Open a fresh TP2.0 channel (up to kDiagReconnectTries, kDiagReconnectGapSec apart).
    // Fails fast on ErrorKind::DeviceOpen; retries ErrorKind::Link.
    [[nodiscard]] Done reconnect(std::string_view label = "diagnostics");

    // Default-session KWP2000 exchange with 80 LL header strip, 0x78 responsePending wait,
    // and boundary abort checks. Also usable by med9faults.
    [[nodiscard]] Result<Bytes> exchange(
        std::span<const std::uint8_t> msg,
        std::optional<std::uint8_t> expect_sid,
        std::string_view what,
        double pending_deadline_sec);

    // Engage KWP2000 AccessTimingParameters Fast Timing (83 00 -> 83 03 <limits>) on the measuring
    // path only. Sticky across channel rebuilds iff the ECU accepted it.
    [[nodiscard]] Result<FastTimingStatus> enable_fast_timing();
    // Clear sticky Fast Timing state; if fast timing is active on the current open channel,
    // rebuild the TP2.0 channel so the ECU reverts to default timing parameters.
    [[nodiscard]] Done disable_fast_timing();

    // Inform this session when another operation rebuilt the TP2.0 channel on the shared Transport,
    // so sticky Fast Timing re-applies automatically on the next measuring batch.
    void notify_channel_generation(std::uint32_t generation) noexcept;

    // Fast batched measuring read: sends `21 <group>` directly on the active channel with
    // `kMeasureDeadlineSec` (0.4 s), RAII `set_fast_poll(true/false)`, one self-healing reconnect
    // per batch on channel drop, and stale-group resync. Missing/NRC groups are omitted;
    // fatal DeviceOpen and Aborted errors propagate to the caller.
    [[nodiscard]] Result<std::vector<MeasuringGroup>> read_measuring_blocks(
        std::span<const std::uint8_t> groups);

    [[nodiscard]] bool fast_timing_enabled() const noexcept { return fast_timing_enabled_; }
    [[nodiscard]] std::uint32_t channel_generation() const noexcept { return channel_generation_; }
    [[nodiscard]] std::optional<std::uint32_t> fast_timing_generation() const noexcept {
        return fast_timing_generation_;
    }

private:
    struct DetailedExchange {
        Result<Bytes> result;
        bool is_nrc = false;
        std::optional<std::uint8_t> nrc;
    };

    [[nodiscard]] bool aborted() const noexcept;
    void say(std::string_view msg);

    [[nodiscard]] Result<Bytes> wait_while_pending(
        Bytes rx,
        std::string_view what,
        double t0,
        double pending_deadline_sec);

    [[nodiscard]] DetailedExchange exchange_detailed(
        std::span<const std::uint8_t> msg,
        std::optional<std::uint8_t> expect_sid,
        std::string_view what,
        double pending_deadline_sec);

    [[nodiscard]] Result<FastTimingStatus> apply_fast_timing();
    [[nodiscard]] Done reapply_fast_timing_if_stale();
    [[nodiscard]] Result<std::optional<std::vector<MeasuringField>>> fields_for_group(
        std::uint8_t group,
        std::span<const std::uint8_t> reply);

    Transport& tx_;
    Clock& clock_;
    DiagCallbacks callbacks_;

    std::uint32_t channel_generation_ = 0U;
    bool fast_timing_enabled_ = false;
    std::optional<std::uint32_t> fast_timing_generation_;
    std::optional<std::uint32_t> fast_timing_attempted_generation_;
};

} // namespace med9::diag
