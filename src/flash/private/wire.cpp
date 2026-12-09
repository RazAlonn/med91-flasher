#include "wire.hpp"

namespace med9::flash::wire {

std::uint32_t sa2_key(std::uint32_t seed) noexcept {
    std::uint32_t key = seed;
    for (int round = 0; round < 5; ++round) {
        const std::uint32_t msb = key & 0x80000000U;
        key <<= 1U;
        if (msb != 0U) {
            key = (key ^ kSa2Const) & 0xFFFFFFFEU;
        }
    }
    return key;
}

Bytes f_request_seed() {
    return Bytes{0x27U, 0x01U};
}

Bytes f_send_key(std::uint32_t key) {
    Bytes out;
    out.reserve(6U);
    out.push_back(0x27U);
    out.push_back(0x02U);
    proto::append_be32(out, key);
    return out;
}

Bytes f_start_programming() {
    return Bytes{0x10U, 0x85U};
}

Result<Bytes> f_erase(std::uint32_t start, std::uint32_t end) {
    Bytes out;
    out.reserve(14U);
    out.push_back(0x31U);
    out.push_back(0xC4U);
    MED9_TRY_DONE(proto::append_be24(out, start));
    MED9_TRY_DONE(proto::append_be24(out, end));
    out.insert(out.end(), kEraseTail.begin(), kEraseTail.end());
    return out;
}

Bytes f_routine_results(std::uint8_t rid) {
    return Bytes{0x33U, rid};
}

Result<Bytes> f_request_download(std::uint32_t start, std::uint32_t size) {
    // KWP2000 RequestDownload: 0x34, memoryAddress(3), dataFormatId(1)=0x11, size(3).
    // dataFormatId MUST be 0x11 and MUST sit between address and size (0x00 -> NRC 0x40;
    // wrong position -> size misparse -> NRC 0x42).
    Bytes out;
    out.reserve(8U);
    out.push_back(0x34U);
    MED9_TRY_DONE(proto::append_be24(out, start));
    out.push_back(0x11U);
    MED9_TRY_DONE(proto::append_be24(out, size));
    return out;
}

Bytes f_transfer_exit() {
    return Bytes{0x37U};
}

Result<Bytes> f_checksum(std::uint32_t start, std::uint32_t end, std::uint16_t cksum16) {
    Bytes out;
    out.reserve(10U);
    out.push_back(0x31U);
    out.push_back(0xC5U);
    MED9_TRY_DONE(proto::append_be24(out, start));
    MED9_TRY_DONE(proto::append_be24(out, end));
    proto::append_be16(out, cksum16);
    return out;
}

} // namespace med9::flash::wire
