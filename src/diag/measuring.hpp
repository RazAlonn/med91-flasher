#pragma once

#include "result.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace med9::diag {

class DiagCatalog;

// One decoded measuring-block field from a KWP2000 `61 <group> [type a b]xN` reply.
// Raw bytes are always preserved. Numeric types carry `value` + `unit` (`text == nullopt`,
// `known == true`). Textual/enum/bitfield types carry `text` (`value == NaN`, `known == true`).
// Placeholder/reserved/unknown types render raw (`known == false`, `value == NaN`).
struct MeasuringField {
    std::uint8_t raw_type = 0U;
    std::uint8_t a = 0U;
    std::uint8_t b = 0U;
    double value = std::numeric_limits<double>::quiet_NaN();
    std::string unit;
    std::optional<std::string> text;
    bool known = false;
};

struct MeasuringGroup {
    std::uint8_t group = 0U;
    std::vector<MeasuringField> fields;
};

// KWP2000 ReadDataByLocalIdentifier request for measuring group `21 <group>`.
[[nodiscard]] constexpr std::array<std::uint8_t, 2> measuring_request(std::uint8_t group) noexcept {
    return {0x21U, group};
}

// Decode one (type, a, b) measuring triple using the car-verified VAG formula table (0x00..0xA7).
[[nodiscard]] MeasuringField decode_field(std::uint8_t raw_type, std::uint8_t a, std::uint8_t b);

// Parse a `61 <group> [type a b]xN` reply into the group number and up to 4 displayed fields (F0..F3).
// MED9.1 packs 8 triples on the wire, but only the first 4 are displayed measurements (trailing
// triples are internal/padding, often `25 00 00`).
[[nodiscard]] Result<MeasuringGroup> parse_measuring_reply(std::span<const std::uint8_t> reply);

// Display decimal precision per measuring type byte (0..4; default 1).
[[nodiscard]] std::uint8_t decimals_for(std::uint8_t raw_type) noexcept;

// Default label for a measuring type byte (used for freeze frames and unlabeled measuring fields).
// Blank or out-of-range types return "Value".
[[nodiscard]] std::string_view default_label(std::uint8_t raw_type) noexcept;

// Default unit string for a measuring type byte, preserving the exact leading-space convention
// (e.g. " /min", " mbar", " V", but "°C" with no leading space) so value + default_unit(t)
// formats cleanly for freeze frames. Out-of-range types return "".
[[nodiscard]] std::string_view default_unit(std::uint8_t raw_type) noexcept;

// Trimmed unit suitable for live measuring tables and CSV column headers: prefers field.unit,
// falling back to trimmed default_unit(field.raw_type) for known numeric fields.
[[nodiscard]] std::string_view display_unit(const MeasuringField& field) noexcept;

// Locale-independent fixed-precision decimal formatting (always '.' decimal separator, no "-0.0").
[[nodiscard]] std::string format_fixed(double value, std::uint8_t decimals);

// Format one measuring field's display text:
// - Type 0x25 resolves status strings via `catalog` (`fault_codes.json[ab16 + 90000]`),
//   returning " " for 0, "TNF aaa bbb" when missing from a loaded catalog, or "TXT aaa bbb"
//   when `catalog` is null.
// - Other textual/raw fields return `field.text`.
// - Numeric fields format `field.value` to `decimals_for(field.raw_type)` decimal places.
[[nodiscard]] std::string format_field_value(
    const MeasuringField& field,
    const DiagCatalog* catalog = nullptr);

} // namespace med9::diag
