#pragma once

// PRIVATE TO med9flash: holds programming-session and write-path KWP2000 builders
// (SA2, 10 85, 31 C4, 33, 34, 37, 31 C5). Never include from outside src/flash/.

#include "protocol.hpp"
#include "result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace med9::flash::wire {

// MED9.1 SA2 shift-XOR constant (5 rounds, verified identical to reference over 300k seeds).
inline constexpr std::uint32_t kSa2Const = 0x5FBD5DBDU;

// Fixed MED9.1 erase routine parameters for KWP 31 C4.
inline constexpr std::array<std::uint8_t, 6> kEraseTail = {
    0x01U, 0xDCU, 0x5AU, 0x10U, 0x00U, 0xBFU,
};

// Cal-only region: erase span == write span (192 KiB). Bootloader and OS untouched.
inline constexpr std::uint32_t kCalStart = 0x1C0000U;
inline constexpr std::uint32_t kCalEnd = 0x1F0000U;
inline constexpr std::size_t kBinSize = 0x200000U;

// 1 authoritative + 4 extra = 5 cal 31 C5 passes so ECU finalize counter reaches 4 and fires
// EEPROM 0x288=0 once (+1 visible flash counter). Do not change.
inline constexpr std::size_t kFinalizeCalRepeat = 4U;

inline constexpr std::string_view kConfirmToken = "FLASH";

// MED9.1 SA2 key from a 32-bit seed (rotate-left XOR 0x5FBD5DBD masked & 0xFFFFFFFE, 5 rounds).
[[nodiscard]] std::uint32_t sa2_key(std::uint32_t seed) noexcept;

// Security access & programming-session KWP2000 request builders (no leading length byte).
[[nodiscard]] Bytes f_request_seed();
[[nodiscard]] Bytes f_send_key(std::uint32_t key);
[[nodiscard]] Bytes f_start_programming();
[[nodiscard]] Result<Bytes> f_erase(std::uint32_t start, std::uint32_t end);
[[nodiscard]] Bytes f_routine_results(std::uint8_t rid);
[[nodiscard]] Result<Bytes> f_request_download(std::uint32_t start, std::uint32_t size);
[[nodiscard]] Bytes f_transfer_exit();
[[nodiscard]] Result<Bytes> f_checksum(std::uint32_t start, std::uint32_t end, std::uint16_t cksum16);

} // namespace med9::flash::wire
