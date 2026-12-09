#pragma once

#include "catalog.hpp"
#include "diag.hpp"
#include "measuring.hpp"
#include "result.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace med9::faults {

// Wire response deadline for default-session DTC, Freeze Frame, and Clear requests (seconds).
inline constexpr double kFaultsDeadlineSec = 5.0;

// "No fault codes" sentinel entry returned by a healthy MED9.1 (`58 01 FF FF 88`).
// Dropped by `parse_faults_reply`, yielding an empty fault list.
inline constexpr std::array<std::uint8_t, 3> kNoFaultsSentinel = {0xFFU, 0xFFU, 0x88U};

// One decoded 3-byte KWP2000 Diagnostic Trouble Code (`[code_hi, code_lo, status]`).
struct FaultCode {
    std::uint16_t code = 0U;   // 16-bit code (`hi << 8 | lo`), also the decimal VAG fault number
    std::uint8_t status = 0U;  // raw KWP2000 status byte
    std::string sae_code;      // SAE J2012 code: top-2-bit P/C/B/U + 4 uppercase hex digits
    std::string vag_code;      // 5-digit zero-padded decimal VAG number (e.g. "00526", "12313")
    std::string status_bits;   // 8 bits MSB->LSB (e.g. "01100100")
    std::string description;   // looked up in fault_codes.json[code + 100000], empty if absent

    [[nodiscard]] friend bool operator==(const FaultCode&, const FaultCode&) = default;
};

// One environmental measurement row inside a DTC freeze frame.
struct FreezeField {
    std::string label; // default_label(field.raw_type)
    diag::MeasuringField field;
};

// Decoded KWP2000 ReadFreezeFrameData (`52 ...`) response.
struct FreezeFrame {
    std::uint8_t status = 0U;
    std::string status_bits; // 8 bits MSB->LSB
    std::uint8_t priority = 0U;
    std::uint8_t frequency = 0U;
    std::uint8_t reset_counter = 0U;
    std::uint32_t mileage_km = 0U;
    std::uint8_t time_indication = 0U;
    std::string date; // "YYYY.MM.DD" (FAT-packed u16, base 2000; 0x0000 -> "2000.00.00")
    std::string time; // "HH:MM:SS" (FAT-packed u24)
    std::vector<FreezeField> measurements;
    std::uint16_t code16 = 0U; // DTC code echoed at the end of the reply
};

// Result of an atomic Clear Faults (`14 FF 00` -> `54`) + immediate Re-read (`18 00 FF 00`).
// If `cleared` is true and `reread_ok` is false, callers MUST NOT assume zero faults remain.
struct ClearFaultsReport {
    bool cleared = false;
    bool reread_ok = false;
    std::vector<FaultCode> remaining;
    std::string reread_error;
};

// KWP2000 ReadDiagnosticTroubleCodesByStatus request (`18 00 FF 00`, positive response `0x58`).
[[nodiscard]] constexpr std::array<std::uint8_t, 4> read_faults_request() noexcept {
    return {0x18U, 0x00U, 0xFFU, 0x00U};
}

// KWP2000 ReadFreezeFrameData request (`12 00 04 <hi> <lo>`, positive response `0x52`).
[[nodiscard]] constexpr std::array<std::uint8_t, 5> freeze_frame_request(
    std::uint16_t code16) noexcept {
    return {
        0x12U,
        0x00U,
        0x04U,
        static_cast<std::uint8_t>((code16 >> 8U) & 0xFFU),
        static_cast<std::uint8_t>(code16 & 0xFFU),
    };
}

// Decode one 3-byte `[hi, lo, status]` KWP2000 DTC entry and optionally enrich description
// from `catalog` (`fault_codes.json[code16 + 100000]`).
[[nodiscard]] FaultCode decode_fault_entry(
    std::uint8_t hi,
    std::uint8_t lo,
    std::uint8_t status,
    const diag::DiagCatalog* catalog = nullptr);

// Parse a KWP2000 `58 <numberOfDTC> [hi lo status]xN` reply.
// Drops the `FF FF 88` "no faults" sentinel, accepts bare `58` or `58 00` as empty,
// caps iteration at available buffer bytes, and ignores trailing partial bytes (< 3).
[[nodiscard]] Result<std::vector<FaultCode>> parse_faults_reply(
    std::span<const std::uint8_t> reply,
    const diag::DiagCatalog* catalog = nullptr);

// Parse a KWP2000 `52 ... 04 <code16>` freeze-frame reply.
// Fails closed if SID != 0x52, length < 20, or the 0x04 snapshot terminator marker is absent.
[[nodiscard]] Result<FreezeFrame> parse_freeze_frame(std::span<const std::uint8_t> reply);

// Format a decoded freeze frame into plain-English display lines (two "Freeze Frame:" blocks:
// metadata followed by environmental measurements when present).
[[nodiscard]] std::vector<std::string> format_freeze_frame_lines(
    const FreezeFrame& ff,
    const diag::DiagCatalog* catalog = nullptr);

// Join `format_freeze_frame_lines` into multi-line text (each line terminated with `\n`).
[[nodiscard]] std::string format_freeze_frame(
    const FreezeFrame& ff,
    const diag::DiagCatalog* catalog = nullptr);

// Default-session ECU operations (no 10 85, no SA2).

// Open a fresh TP2.0 channel and read stored fault codes (`18 00 FF 00` -> `58 ...`).
[[nodiscard]] Result<std::vector<FaultCode>> read_faults(
    diag::DiagSession& session,
    const diag::DiagCatalog* catalog = nullptr);

// Open a fresh TP2.0 channel and read the freeze frame (`12 00 04 <code16>` -> `52 ...`).
[[nodiscard]] Result<FreezeFrame> read_freeze_frame(
    diag::DiagSession& session,
    std::uint16_t code16);

// Open a fresh TP2.0 channel, clear fault memory (`14 FF 00` -> `54`, built behind the
// `src/faults/private/` wall), and immediately re-read (`18 00 FF 00` -> `58 ...`) atomically.
// - If channel setup or `14 FF 00` fails, returns `Error` (nothing cleared).
// - Once `0x54` succeeds, ALWAYS performs the re-read; if re-read fails, returns `Ok` with
//   `cleared = true`, `reread_ok = false`, empty `remaining`, and a plain-English `reread_error`.
[[nodiscard]] Result<ClearFaultsReport> clear_faults_and_reread(
    diag::DiagSession& session,
    const diag::DiagCatalog* catalog = nullptr);

} // namespace med9::faults
