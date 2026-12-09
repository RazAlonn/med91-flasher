#include "coderobert.hpp"

#include <algorithm>

namespace med9::flash::coderobert {

std::uint32_t region_sum(std::span<const std::uint8_t> region) noexcept {
    std::uint32_t acc = 0U;
    for (const std::uint8_t b : region) {
        acc += static_cast<std::uint32_t>(b);
    }
    return acc;
}

Bytes build_region_buffer(std::span<const std::uint8_t> region) {
    Bytes buf;
    buf.reserve(region.size() + 0x400U);
    buf.push_back(0x1AU);
    buf.push_back(0x01U);

    std::size_t i = 0U;
    // Emit full 0x3FFF chunks while remaining > 0x3FFE.
    // An exact multiple of 0x3FFF exits with rem == 0 and still emits the trailing 00 00 header.
    while (region.size() - i > kChunkGuard) {
        buf.push_back(0x3FU);
        buf.push_back(0xFFU);
        const auto chunk = region.subspan(i, kChunk);
        buf.insert(buf.end(), chunk.begin(), chunk.end());
        i += kChunk;
    }

    const std::size_t rem = region.size() - i;
    proto::append_be16(buf, static_cast<std::uint16_t>(rem));
    const auto tail = region.subspan(i, rem);
    buf.insert(buf.end(), tail.begin(), tail.end());

    // Trailer: 0xC0 + BE32 wrapping sum of raw region bytes.
    const std::uint32_t sum = region_sum(region);
    buf.push_back(0xC0U);
    proto::append_be32(buf, sum);

    // Rolling XOR from offset 2 with "CodeRobert".
    for (std::size_t off = 2U; off < buf.size(); ++off) {
        buf.at(off) ^= kKey.at((off - 2U) % kKey.size());
    }
    return buf;
}

std::vector<Bytes> transfer_data_frames(std::span<const std::uint8_t> encoded_buffer) {
    std::vector<Bytes> frames;
    const std::size_t frame_count = (encoded_buffer.size() + kTransferDataMax - 1U) / kTransferDataMax;
    frames.reserve(frame_count);

    std::size_t off = 0U;
    while (off < encoded_buffer.size()) {
        const std::size_t n = std::min(encoded_buffer.size() - off, kTransferDataMax);
        Bytes frame;
        frame.reserve(n + 2U);
        frame.push_back(static_cast<std::uint8_t>(n + 1U)); // SID + payload bytes
        frame.push_back(0x36U);                             // TransferData
        const auto slice = encoded_buffer.subspan(off, n);
        frame.insert(frame.end(), slice.begin(), slice.end());
        frames.push_back(std::move(frame));
        off += n;
    }
    return frames;
}

Bytes unwrap_payload(std::span<const std::uint8_t> payload) {
    if (payload.size() < 2U) {
        return {};
    }
    const auto head = payload.subspan(0U, 2U);
    if (head[0] != 0x1AU || head[1] != 0x01U) {
        return {};
    }

    Bytes plain(payload.begin(), payload.end());
    for (std::size_t i = 2U; i < plain.size(); ++i) {
        plain.at(i) ^= kKey.at((i - 2U) % kKey.size());
    }

    Bytes out;
    std::size_t pos = 2U;
    while (pos < plain.size() && (plain.size() - pos) >= 2U && plain.at(pos) != 0xC0U) {
        const auto hi = static_cast<std::size_t>(plain.at(pos));
        const auto lo = static_cast<std::size_t>(plain.at(pos + 1U));
        const std::size_t chunk_len = (hi << 8U) | lo;
        pos += 2U;
        const std::size_t avail = plain.size() - pos;
        const std::size_t take = std::min(chunk_len, avail);
        out.insert(
            out.end(),
            plain.begin() + static_cast<std::ptrdiff_t>(pos),
            plain.begin() + static_cast<std::ptrdiff_t>(pos + take));
        pos += take;
    }
    return out;
}

} // namespace med9::flash::coderobert
