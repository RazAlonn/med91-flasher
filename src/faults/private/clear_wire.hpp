#pragma once

#include <array>
#include <cstdint>

namespace med9::faults::detail {

// KWP2000 ClearDiagnosticInformation (`14 FF 00` -> `54`, clear all fault memory).
// Kept behind src/faults/private/ so other modules cannot emit DTC-clear frames directly.
//
// MED9.1 uses the legacy KWP2000 3-byte form `14 FF 00` (not the 4-byte UDS `14 FF FF FF`):
// `14 FF 00 -> 7F 14 78 (responsePending) -> 54 FF 00`.
inline constexpr std::uint8_t kClearDtcsPositiveSid = 0x54U;

[[nodiscard]] constexpr std::array<std::uint8_t, 3> clear_dtcs_request() noexcept {
    return {0x14U, 0xFFU, 0x00U};
}

} // namespace med9::faults::detail
