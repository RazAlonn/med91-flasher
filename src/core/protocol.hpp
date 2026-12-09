#pragma once

#include "result.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace med9 {

using Bytes = std::vector<std::uint8_t>;

namespace proto {

// Checked big-endian span helpers (explicit bit-shifts only; never bare-index external bytes).
[[nodiscard]] Result<std::uint8_t> read_u8(std::span<const std::uint8_t> data, std::size_t offset);
[[nodiscard]] Result<std::uint16_t> read_be16(std::span<const std::uint8_t> data, std::size_t offset);
[[nodiscard]] Result<std::uint32_t> read_be32(std::span<const std::uint8_t> data, std::size_t offset);
[[nodiscard]] Done write_be32(std::span<std::uint8_t> data, std::size_t offset, std::uint32_t value);

void append_be16(Bytes& out, std::uint16_t value);
// Rejects values > 0x00FFFFFF so a 24-bit wire address can never silently truncate.
[[nodiscard]] Done append_be24(Bytes& out, std::uint32_t value);
void append_be32(Bytes& out, std::uint32_t value);

// Standard CRC-32 (reflected, poly 0xEDB88320, init/final 0xFFFFFFFF).
// Matches the MED9.1 firmware CRC table.
[[nodiscard]] std::uint32_t crc32(std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] std::uint16_t region_checksum16(std::span<const std::uint8_t> region_data) noexcept;

// Read-only / default-session KWP2000 request builders (no leading length byte; TP2.0 frames length).
[[nodiscard]] Bytes f_read_id(std::uint8_t local_id);
[[nodiscard]] Bytes f_stop_session();
[[nodiscard]] Bytes f_stop_communication();

// AccessTimingParameters (0x83) - ECU-side fast-timing negotiation for measuring blocks only.
// Sequence: 83 00 -> C3 00 <limits> -> 83 03 <limits> -> C3 03.
[[nodiscard]] Bytes f_access_timing_read_limits();
[[nodiscard]] Bytes f_access_timing_set(std::span<const std::uint8_t> limits);

// Strips an outer KWP `80 LL` length header when `LL` matches the remaining payload length
// (e.g. `80 03 7F 10 78` -> `7F 10 78`), leaving bare replies and mismatched frames untouched.
[[nodiscard]] Bytes strip_kwp_header(std::span<const std::uint8_t> frame);

// Identification text & VW part-number scanners (used for both ECU ident blobs and cal binaries).
[[nodiscard]] std::vector<std::string> ascii_ids(std::span<const std::uint8_t> blob);
[[nodiscard]] std::vector<std::string> vw_part_numbers(std::span<const std::uint8_t> blob);
[[nodiscard]] std::string_view vw_pn_base(std::string_view part_number) noexcept;

} // namespace proto
} // namespace med9
