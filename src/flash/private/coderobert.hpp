#pragma once

// PRIVATE TO med9flash: TransferData payload framing and "CodeRobert" rolling XOR.
// Never include from outside src/flash/.

#include "protocol.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace med9::flash::coderobert {

// 10-byte MED9.1 TransferData rolling XOR key: ASCII "CodeRobert".
inline constexpr std::array<std::uint8_t, 10> kKey = {
    0x43U, 0x6FU, 0x64U, 0x65U, 0x52U, 0x6FU, 0x62U, 0x65U, 0x72U, 0x74U,
};

// Inner framing chunk size (0x3FFF bytes) and loop guard (emit full chunk while remaining > 0x3FFE).
inline constexpr std::size_t kChunk = 0x3FFFU;
inline constexpr std::size_t kChunkGuard = 0x3FFEU;

// Max TransferData payload bytes per 0x36 frame (leading length byte = data_len + 1, full = 0xF1).
inline constexpr std::size_t kTransferDataMax = 240U;

// Wrapping 32-bit sum of all raw region bytes (placed in the in-payload 0xC0 trailer).
// Note: NOT the KWP 31 C5 checksum (which is CRC-32 low 16 bits via proto::region_checksum16).
[[nodiscard]] std::uint32_t region_sum(std::span<const std::uint8_t> region) noexcept;

// Build framed + "CodeRobert"-XOR'd TransferData buffer for one flash region:
//   1A 01 | [3F FF + 16383 bytes]* | [BE16 rem + rem bytes] | C0 | BE32(region_sum)
// then XOR from offset 2 onward with kKey[(offset - 2) % 10].
[[nodiscard]] Bytes build_region_buffer(std::span<const std::uint8_t> region);

// Split an encoded region buffer into KWP TransferData frames: [len = n + 1, 0x36, <=240 bytes].
[[nodiscard]] std::vector<Bytes> transfer_data_frames(std::span<const std::uint8_t> encoded_buffer);

// Inverse of build_region_buffer (for self-tests): de-XOR and de-frame back to raw region bytes.
// Hardened against short/malformed buffers (never indexes out of bounds).
[[nodiscard]] Bytes unwrap_payload(std::span<const std::uint8_t> payload);

} // namespace med9::flash::coderobert
