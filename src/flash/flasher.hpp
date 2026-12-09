#pragma once

#include "result.hpp"
#include "transport.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace med9::flash {

// MED9.1 KWP2000 flash timing constants (seconds).
inline constexpr double kSettleAfter1085Sec = 0.20;
inline constexpr double kSettleAfterEraseSec = 2.0;
inline constexpr double kReconnectGapSec = 1.0;
inline constexpr std::uint32_t kReconnectTries = 10U;
inline constexpr double kPollGapSec = 0.02;
inline constexpr double kSeedGapSec = 0.10;
inline constexpr double kEraseDeadlineSec = 60.0;
inline constexpr double kChecksumDeadlineSec = kEraseDeadlineSec;
inline constexpr double kRecvGapToleranceSec = 8.0;

enum class CalStage {
    Untouched,
    EraseMayHaveRun,
    WriteStarted,
};

enum class FlashVerdict {
    Confirmed,
    ChecksumUnconfirmed,
    FinalizeUnconfirmed,
};

enum class ReconnectReason {
    Initial,
    AfterProgramming,
    AfterErase,
    Diagnostic,
};

struct ByteSpan {
    std::size_t start = 0U;
    std::size_t length = 0U;

    [[nodiscard]] friend bool operator==(const ByteSpan&, const ByteSpan&) = default;
};

struct FrameRecord {
    std::string what;
    Bytes tx;
    Bytes rx;
    std::optional<std::uint8_t> nrc;
    double ms = 0.0;
};

struct IdentLid {
    std::uint8_t lid = 0U;
    Bytes data;

    [[nodiscard]] friend bool operator==(const IdentLid&, const IdentLid&) = default;
};

struct FlashCallbacks {
    std::function<void(std::string_view)> log;
    std::function<void(double, std::string_view)> progress;
    std::function<void(const FrameRecord&)> frame_log;
    // Optional operator abort flag checked strictly at boundaries (never mid-frame).
    const std::atomic<bool>* abort_flag = nullptr;
};

// Move-only token proving a 2 MB MED9.1 binary passed offline validation
// (exact 2 MB size + 132-descriptor BE16 checksum auto-fix + advisory scans).
// Only prepare_cal() can construct one.
class PreparedCal {
public:
    PreparedCal(const PreparedCal&) = delete;
    PreparedCal& operator=(const PreparedCal&) = delete;
    PreparedCal(PreparedCal&&) noexcept = default;
    PreparedCal& operator=(PreparedCal&&) noexcept = default;
    ~PreparedCal() = default;

    [[nodiscard]] std::span<const std::uint8_t> image() const noexcept { return image_; }
    [[nodiscard]] std::size_t checksums_fixed() const noexcept { return checksums_fixed_; }
    [[nodiscard]] const std::vector<std::string>& advisories() const noexcept { return advisories_; }

private:
    PreparedCal(Bytes image, std::size_t checksums_fixed, std::vector<std::string> advisories) noexcept
        : image_(std::move(image)),
          checksums_fixed_(checksums_fixed),
          advisories_(std::move(advisories)) {}

    friend Result<PreparedCal> prepare_cal(std::span<const std::uint8_t> raw_image);

    Bytes image_;
    std::size_t checksums_fixed_ = 0U;
    std::vector<std::string> advisories_;
};

// Offline advisory scanners (warn only, never block).
// 1. Non-0xFF bytes in the cal boot descriptor area 0x1C0100..0x1C013F (64 bytes).
[[nodiscard]] std::optional<std::string> cal_boot_descriptor_warning(std::span<const std::uint8_t> bin);
// 2. Contiguous runs of non-0x00/non-0xFF bytes in the second cal sector 0x1F0000..0x200000.
[[nodiscard]] std::vector<ByteSpan> out_of_scope_data(std::span<const std::uint8_t> bin);

// Offline image check: validates 2 MB size, auto-fixes 132-descriptor BE16 checksums, and collects advisories.
[[nodiscard]] Result<PreparedCal> prepare_cal(std::span<const std::uint8_t> raw_image);

// Actionable hardware hint appended to an initial reconnect failure based on OBD voltage presence.
[[nodiscard]] std::string_view wedge_hint(const VoltageReading& voltage) noexcept;

// MED9.1 calibration-only flasher (0x1C0000..0x1F0000, 192 KiB).
class Med9Flasher {
public:
    Med9Flasher(Transport& transport, Clock& clock, FlashCallbacks callbacks = {});

    // Open a fresh TP2.0 channel (up to kReconnectTries, kReconnectGapSec apart).
    // Fails fast on ErrorKind::DeviceOpen; retries ErrorKind::Link.
    [[nodiscard]] Done reconnect(ReconnectReason reason, std::string_view diag_label = {});

    // Read ECU identification LIDs (0x86, 0x92, 0x94, 0x9B, 0x9C) in car-proven order.
    Bytes read_ecu_ident();

    // Run SA2 SecurityAccess (27 01 / 27 02). Returns key (0 if already unlocked).
    [[nodiscard]] Result<std::uint32_t> security_access(bool quiet = false);

    // Low-level KWP exchange with 80 LL header stripping, 0x78 responsePending wait, and abort checks.
    [[nodiscard]] Result<Bytes> exchange(
        std::span<const std::uint8_t> msg,
        std::optional<std::uint8_t> expect_sid,
        std::string_view what,
        double pending_deadline_sec);

    // RequestRoutineResults (0x33) fast-poll loop (scopes set_fast_poll(true/false) on all exits).
    [[nodiscard]] Result<Bytes> poll_routine(
        std::uint8_t rid,
        std::string_view what,
        double deadline_sec);

    // Cal-only flash (0x1C0000..0x1F0000). Refuses any confirm_token other than "FLASH"
    // with ErrorKind::NotArmed and CalStage::Untouched.
    [[nodiscard]] Result<FlashVerdict> flash_cal(PreparedCal&& cal, std::string_view confirm_token);

    [[nodiscard]] CalStage cal_stage() const noexcept { return cal_stage_; }
    [[nodiscard]] bool ecu_checksum_confirmed() const noexcept { return ecu_checksum_confirmed_; }
    [[nodiscard]] std::size_t finalize_passes() const noexcept { return finalize_passes_; }
    [[nodiscard]] std::uint32_t channel_generation() const noexcept { return channel_generation_; }
    [[nodiscard]] const Bytes& ecu_ident() const noexcept { return ecu_ident_; }
    [[nodiscard]] const std::vector<IdentLid>& ecu_ident_lids() const noexcept { return ecu_ident_lids_; }
    [[nodiscard]] const std::optional<std::uint8_t>& last_nrc() const noexcept { return last_nrc_; }

private:
    struct DetailedExchange {
        Result<Bytes> result;
        bool answered = false;
        bool is_nrc = false;
        std::optional<std::uint8_t> nrc;
    };

    enum class VerifyStep {
        Answered,
        NoAnswer,
    };

    [[nodiscard]] bool aborted() const noexcept;
    void say(std::string_view msg);
    void report_progress(double frac, std::string_view msg);
    void record_frame(
        std::string_view what,
        std::span<const std::uint8_t> tx,
        std::span<const std::uint8_t> rx,
        double t0_sec);

    DetailedExchange exchange_detailed(
        std::span<const std::uint8_t> msg,
        std::optional<std::uint8_t> expect_sid,
        std::string_view what,
        double pending_deadline_sec);

    DetailedExchange poll_routine_detailed(
        std::uint8_t rid,
        std::string_view what,
        double deadline_sec);

    [[nodiscard]] Done reconnect_and_reauth(ReconnectReason reason);
    void check_identity(std::span<const std::uint8_t> corrected_bin, std::span<const std::uint8_t> ident);

    [[nodiscard]] Done flash_region(
        std::uint32_t start,
        std::uint32_t end_excl,
        std::span<const std::uint8_t> data,
        double p_lo,
        double p_hi);

    [[nodiscard]] Result<VerifyStep> verify_region(
        std::uint32_t start,
        std::uint32_t end_excl,
        std::uint16_t cksum16,
        bool authoritative,
        std::string_view label);

    Transport& tx_;
    Clock& clock_;
    FlashCallbacks callbacks_;

    Bytes ecu_ident_;
    std::vector<IdentLid> ecu_ident_lids_;
    bool ecu_checksum_confirmed_ = false;
    std::size_t finalize_passes_ = 0U;
    CalStage cal_stage_ = CalStage::Untouched;
    std::uint32_t channel_generation_ = 0U;
    std::optional<std::uint8_t> last_nrc_;
};

// Convenience wrapper creating a single-use Med9Flasher and running flash_cal().
[[nodiscard]] Result<FlashVerdict> flash_cal(
    PreparedCal&& cal,
    std::string_view confirm_token,
    Transport& transport,
    Clock& clock,
    CalStage* out_stage = nullptr,
    FlashCallbacks callbacks = {});

} // namespace med9::flash
