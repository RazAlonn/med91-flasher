#include "protocol.hpp"

#include <algorithm>
#include <string>

namespace med9::proto {

namespace {

[[nodiscard]] constexpr bool is_ascii_digit(std::uint8_t b) noexcept {
    return b >= 0x30U && b <= 0x39U;
}

[[nodiscard]] constexpr bool is_ascii_upper(std::uint8_t b) noexcept {
    return b >= 0x41U && b <= 0x5AU;
}

[[nodiscard]] constexpr bool is_ascii_upper_or_digit(std::uint8_t b) noexcept {
    return is_ascii_upper(b) || is_ascii_digit(b);
}

[[nodiscard]] std::string trim_ascii_spaces(std::string_view s) {
    std::size_t begin = 0U;
    while (begin < s.size() && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r' || s[begin] == '\n')) {
        ++begin;
    }
    std::size_t end = s.size();
    while (end > begin && (s[end - 1U] == ' ' || s[end - 1U] == '\t' || s[end - 1U] == '\r' || s[end - 1U] == '\n')) {
        --end;
    }
    return std::string{s.substr(begin, end - begin)};
}

} // namespace

Result<std::uint8_t> read_u8(std::span<const std::uint8_t> data, std::size_t offset) {
    if (offset >= data.size()) {
        return Error::invalid_input("Byte read out of range.");
    }
    return data.subspan(offset, 1U).front();
}

Result<std::uint16_t> read_be16(std::span<const std::uint8_t> data, std::size_t offset) {
    if (offset > data.size() || data.size() - offset < 2U) {
        return Error::invalid_input("Big-endian 16-bit read out of range.");
    }
    const auto s = data.subspan(offset, 2U);
    const auto b0 = static_cast<std::uint16_t>(s[0]);
    const auto b1 = static_cast<std::uint16_t>(s[1]);
    return static_cast<std::uint16_t>((b0 << 8U) | b1);
}

Result<std::uint32_t> read_be32(std::span<const std::uint8_t> data, std::size_t offset) {
    if (offset > data.size() || data.size() - offset < 4U) {
        return Error::invalid_input("Big-endian 32-bit read out of range.");
    }
    const auto s = data.subspan(offset, 4U);
    const auto b0 = static_cast<std::uint32_t>(s[0]);
    const auto b1 = static_cast<std::uint32_t>(s[1]);
    const auto b2 = static_cast<std::uint32_t>(s[2]);
    const auto b3 = static_cast<std::uint32_t>(s[3]);
    return (b0 << 24U) | (b1 << 16U) | (b2 << 8U) | b3;
}

Done write_be32(std::span<std::uint8_t> data, std::size_t offset, std::uint32_t value) {
    if (offset > data.size() || data.size() - offset < 4U) {
        return Error::invalid_input("Big-endian 32-bit write out of range.");
    }
    const auto s = data.subspan(offset, 4U);
    s[0] = static_cast<std::uint8_t>((value >> 24U) & 0xFFU);
    s[1] = static_cast<std::uint8_t>((value >> 16U) & 0xFFU);
    s[2] = static_cast<std::uint8_t>((value >> 8U) & 0xFFU);
    s[3] = static_cast<std::uint8_t>(value & 0xFFU);
    return ok();
}

void append_be16(Bytes& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

Done append_be24(Bytes& out, std::uint32_t value) {
    // Reject >24-bit values explicitly instead of silently truncating a wire address.
    if (value > 0x00FFFFFFU) {
        return Error::invalid_input("24-bit wire value overflow.");
    }
    out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
    return ok();
}

void append_be32(Bytes& out, std::uint32_t value) {
    out.push_back(static_cast<std::uint8_t>((value >> 24U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 16U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<std::uint8_t>(value & 0xFFU));
}

std::uint32_t crc32(std::span<const std::uint8_t> data) noexcept {
    std::uint32_t crc = 0xFFFFFFFFU;
    for (const std::uint8_t byte : data) {
        crc ^= static_cast<std::uint32_t>(byte);
        for (int bit = 0; bit < 8; ++bit) {
            const std::uint32_t mask = ((crc & 1U) != 0U) ? 0xFFFFFFFFU : 0U;
            crc = (crc >> 1U) ^ (0xEDB88320U & mask);
        }
    }
    return ~crc;
}

std::uint16_t region_checksum16(std::span<const std::uint8_t> region_data) noexcept {
    return static_cast<std::uint16_t>(crc32(region_data) & 0xFFFFU);
}

Bytes f_read_id(std::uint8_t local_id) {
    return Bytes{0x1AU, local_id};
}

Bytes f_stop_session() {
    return Bytes{0x20U};
}

Bytes f_stop_communication() {
    return Bytes{0x82U};
}

Bytes f_access_timing_read_limits() {
    return Bytes{0x83U, 0x00U};
}

Bytes f_access_timing_set(std::span<const std::uint8_t> limits) {
    Bytes out;
    out.reserve(2U + limits.size());
    out.push_back(0x83U);
    out.push_back(0x03U);
    out.insert(out.end(), limits.begin(), limits.end());
    return out;
}

Bytes strip_kwp_header(std::span<const std::uint8_t> frame) {
    // On-car 2026-06-13: 10 85 responsePending arrived framed as `80 03 7F 10 78`, hiding
    // 0x78 from a `resp[0] == 0x7F` check. Strip `80 LL` only when LL > 0 and matches length.
    if (frame.size() >= 3U) {
        const auto head = frame.subspan(0U, 2U);
        const std::size_t declared_len = head[1];
        if (head[0] == 0x80U && declared_len > 0U && declared_len == frame.size() - 2U) {
            const auto payload = frame.subspan(2U);
            return Bytes(payload.begin(), payload.end());
        }
    }
    return Bytes(frame.begin(), frame.end());
}

std::vector<std::string> ascii_ids(std::span<const std::uint8_t> blob) {
    std::vector<std::string> out;
    std::string cur;

    auto flush = [&]() {
        std::string trimmed = trim_ascii_spaces(cur);
        const bool has_digit = std::any_of(trimmed.begin(), trimmed.end(), [](char c) {
            return is_ascii_digit(static_cast<std::uint8_t>(c));
        });
        if (trimmed.size() >= 8U && has_digit) {
            out.push_back(std::move(trimmed));
        }
        cur.clear();
    };

    for (const std::uint8_t b : blob) {
        const bool allowed = is_ascii_upper_or_digit(b) ||
            b == static_cast<std::uint8_t>(' ') ||
            b == static_cast<std::uint8_t>('/') ||
            b == static_cast<std::uint8_t>('.') ||
            b == static_cast<std::uint8_t>('-');
        if (allowed) {
            cur.push_back(static_cast<char>(b));
        } else {
            flush();
        }
    }
    flush();
    return out;
}

std::vector<std::string> vw_part_numbers(std::span<const std::uint8_t> blob) {
    // MED9.1 VW part number fixed shape: <d><alnum><alnum> "907" <ddd> <0-2 uppercase>
    // (type code, main group 907, index, optional revision letters). Third place may be a letter
    // (e.g. 06F907115A, 06J907115). No left boundary required (handles contiguous OS copy).
    std::vector<std::string> out;
    const std::size_t n = blob.size();
    std::size_t i = 0U;

    while (i + 9U <= n) {
        const auto w = blob.subspan(i, 9U);
        const bool matches_shape =
            is_ascii_digit(w[0]) &&
            is_ascii_upper_or_digit(w[1]) &&
            is_ascii_upper_or_digit(w[2]) &&
            w[3] == static_cast<std::uint8_t>('9') &&
            w[4] == static_cast<std::uint8_t>('0') &&
            w[5] == static_cast<std::uint8_t>('7') &&
            is_ascii_digit(w[6]) &&
            is_ascii_digit(w[7]) &&
            is_ascii_digit(w[8]);

        if (matches_shape) {
            std::size_t j = i + 9U;
            std::size_t letters = 0U;
            while (j < n && letters < 2U) {
                const std::uint8_t next_byte = blob.subspan(j, 1U).front();
                if (!is_ascii_upper(next_byte)) {
                    break;
                }
                ++j;
                ++letters;
            }
            const bool bounded = (j >= n) || !is_ascii_upper_or_digit(blob.subspan(j, 1U).front());
            if (bounded) {
                const auto tok_span = blob.subspan(i, j - i);
                std::string token;
                token.reserve(tok_span.size());
                for (const std::uint8_t ch : tok_span) {
                    token.push_back(static_cast<char>(ch));
                }
                if (std::find(out.begin(), out.end(), token) == out.end()) {
                    out.push_back(std::move(token));
                }
                i = j;
                continue;
            }
        }
        ++i;
    }
    return out;
}

std::string_view vw_pn_base(std::string_view part_number) noexcept {
    return part_number.size() >= 9U ? part_number.substr(0U, 9U) : part_number;
}

} // namespace med9::proto
