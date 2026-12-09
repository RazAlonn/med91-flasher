#include "faults.hpp"

#include "private/clear_wire.hpp"
#include "protocol.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace med9::faults {
namespace {

constexpr std::uint8_t kReadDtcsPositiveSid = 0x58U;
constexpr std::uint8_t kFreezeFramePositiveSid = 0x52U;
constexpr std::uint8_t kFreezeFrameTerminator = 0x04U;
constexpr std::size_t kFreezeFrameMinBytes = 20U;
constexpr std::size_t kFreezeFrameTriplesStart = 17U;
constexpr std::size_t kFreezeFrameTailBytes = 3U; // [0x04, code_hi, code_lo]

constexpr char kHexUpper[] = "0123456789ABCDEF";

std::string format_hex_byte(std::uint8_t value) {
    std::string out(2U, '0');
    out[0U] = kHexUpper[(value >> 4U) & 0x0FU];
    out[1U] = kHexUpper[value & 0x0FU];
    return out;
}

std::string format_hex_bytes(std::span<const std::uint8_t> bytes) {
    std::string out;
    if (bytes.empty()) {
        return out;
    }
    out.reserve(bytes.size() * 3U - 1U);
    for (std::size_t i = 0U; i < bytes.size(); ++i) {
        if (i > 0U) {
            out.push_back(' ');
        }
        const auto byte_res = proto::read_u8(bytes, i);
        if (!byte_res.ok()) {
            break;
        }
        const std::uint8_t b = byte_res.value();
        out.push_back(kHexUpper[(b >> 4U) & 0x0FU]);
        out.push_back(kHexUpper[b & 0x0FU]);
    }
    return out;
}

std::string format_bits8(std::uint8_t status) {
    std::string out(8U, '0');
    for (std::size_t i = 0U; i < 8U; ++i) {
        const unsigned int shift = static_cast<unsigned int>(7U - i);
        if (((static_cast<unsigned int>(status) >> shift) & 1U) != 0U) {
            out[i] = '1';
        }
    }
    return out;
}

std::string format_dec_padded(std::uint32_t value, std::size_t width) {
    std::string digits = std::to_string(value);
    if (digits.size() >= width) {
        return digits;
    }
    return std::string(width - digits.size(), '0') + digits;
}

std::string format_sae_code(std::uint16_t code16) {
    char letter = 'P';
    std::uint16_t masked = 0U;
    if (code16 < 0x4000U) {
        letter = 'P';
        masked = code16;
    } else if (code16 < 0x8000U) {
        letter = 'C';
        masked = static_cast<std::uint16_t>(code16 - 0x4000U);
    } else if (code16 < 0xC000U) {
        letter = 'B';
        masked = static_cast<std::uint16_t>(code16 - 0x8000U);
    } else {
        letter = 'U';
        masked = static_cast<std::uint16_t>(code16 - 0xC000U);
    }

    std::string out(5U, '0');
    out[0U] = letter;
    out[1U] = kHexUpper[(masked >> 12U) & 0x0FU];
    out[2U] = kHexUpper[(masked >> 8U) & 0x0FU];
    out[3U] = kHexUpper[(masked >> 4U) & 0x0FU];
    out[4U] = kHexUpper[masked & 0x0FU];
    return out;
}

// Render the freeze-frame "Date" word (FAT-packed u16, base year 2000):
// day = v & 0x1F, month = (v >> 5) & 0x0F, year = 2000 + (v >> 9).
// Null/zero word 0x0000 renders "2000.00.00" identically to on-car captures.
std::string format_freeze_date(std::uint16_t packed) {
    const std::uint32_t day = static_cast<std::uint32_t>(packed & 0x1FU);
    const std::uint32_t month = static_cast<std::uint32_t>((packed >> 5U) & 0x0FU);
    const std::uint32_t year = 2000U + static_cast<std::uint32_t>(packed >> 9U);
    return format_dec_padded(year, 4U) + "." + format_dec_padded(month, 2U) + "." +
           format_dec_padded(day, 2U);
}

// Render the freeze-frame "Time" word (FAT-packed 24-bit reply[14..17]):
// sec = v & 0x3F, min = (v >> 6) & 0x3F, hour = (v >> 12) & 0x1F.
// Capture-proven: 0x012E5E -> "18:57:30", 0x013D2E -> "19:52:46".
std::string format_freeze_time(std::uint32_t packed) {
    const std::uint32_t sec = packed & 0x3FU;
    const std::uint32_t min = (packed >> 6U) & 0x3FU;
    const std::uint32_t hour = (packed >> 12U) & 0x1FU;
    return format_dec_padded(hour, 2U) + ":" + format_dec_padded(min, 2U) + ":" +
           format_dec_padded(sec, 2U);
}

Result<std::uint32_t> read_be24(std::span<const std::uint8_t> data, std::size_t offset) {
    MED9_TRY(b0, proto::read_u8(data, offset));
    MED9_TRY(b1, proto::read_u8(data, offset + 1U));
    MED9_TRY(b2, proto::read_u8(data, offset + 2U));
    return (static_cast<std::uint32_t>(b0) << 16U) |
           (static_cast<std::uint32_t>(b1) << 8U) |
           static_cast<std::uint32_t>(b2);
}

std::string format_freeze_measurement(
    const diag::MeasuringField& field,
    const diag::DiagCatalog* catalog) {
    const std::string value_text = diag::format_field_value(field, catalog);
    if (field.raw_type == 0x25U || field.text.has_value() || !field.known) {
        return value_text;
    }
    // Preserve exact leading-space convention in default_unit (e.g. " /min", " mbar", " V",
    // while temperature unit "°C" has no leading space -> "27.0°C", "1007 /min", "11.049 V").
    const std::string_view unit = diag::default_unit(field.raw_type);
    std::string out;
    out.reserve(value_text.size() + unit.size());
    out.append(value_text);
    out.append(unit);
    return out;
}

} // namespace

FaultCode decode_fault_entry(
    std::uint8_t hi,
    std::uint8_t lo,
    std::uint8_t status,
    const diag::DiagCatalog* catalog) {
    const std::uint16_t code16 = static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(hi) << 8U) | static_cast<std::uint16_t>(lo));

    FaultCode out;
    out.code = code16;
    out.status = status;
    out.sae_code = format_sae_code(code16);
    out.vag_code = format_dec_padded(static_cast<std::uint32_t>(code16), 5U);
    out.status_bits = format_bits8(status);
    if (catalog != nullptr) {
        const auto desc = catalog->fault_description(code16);
        if (desc.has_value()) {
            out.description.assign(desc->data(), desc->size());
        }
    }
    return out;
}

Result<std::vector<FaultCode>> parse_faults_reply(
    std::span<const std::uint8_t> reply,
    const diag::DiagCatalog* catalog) {
    const auto sid_res = proto::read_u8(reply, 0U);
    if (!sid_res.ok() || sid_res.value() != kReadDtcsPositiveSid) {
        return Error::protocol(
            "Not a fault-code reply (expected 0x58): [" + format_hex_bytes(reply) + "]");
    }

    // Wire framing: `58 <numberOfDTC> [hi lo status]xN` (ISO 14230-3 readDTCByStatus).
    // Capture-proven on MED9.1 (`58 01 30 19 64` -> count=1, P3019, status 0x64): both the 0x58
    // SID and the <numberOfDTC> byte MUST be skipped. A bare `0x58` with no count byte means
    // zero faults.
    if (reply.size() == 1U) {
        return std::vector<FaultCode>{};
    }

    MED9_TRY(count_u8, proto::read_u8(reply, 1U));
    const std::size_t count = static_cast<std::size_t>(count_u8);
    const std::span<const std::uint8_t> entries = reply.subspan(2U);

    std::vector<FaultCode> out;
    std::size_t offset = 0U;
    std::size_t consumed = 0U;

    // Honour <numberOfDTC>, capped by available buffer bytes so a truncated/garbled frame
    // cannot over-read; trailing partial bytes (< 3) are ignored.
    while (consumed < count && offset + 3U <= entries.size()) {
        MED9_TRY(hi, proto::read_u8(entries, offset));
        MED9_TRY(lo, proto::read_u8(entries, offset + 1U));
        MED9_TRY(st, proto::read_u8(entries, offset + 2U));

        // The `FF FF 88` "no faults" sentinel is dropped from output while still counting against
        // <numberOfDTC> (on a healthy ECU it is the sole entry with count == 1).
        const bool is_sentinel =
            (hi == kNoFaultsSentinel[0U] &&
             lo == kNoFaultsSentinel[1U] &&
             st == kNoFaultsSentinel[2U]);
        if (!is_sentinel) {
            out.push_back(decode_fault_entry(hi, lo, st, catalog));
        }

        offset += 3U;
        ++consumed;
    }

    return out;
}

Result<FreezeFrame> parse_freeze_frame(std::span<const std::uint8_t> reply) {
    const auto sid_res = proto::read_u8(reply, 0U);
    if (!sid_res.ok() || sid_res.value() != kFreezeFramePositiveSid ||
        reply.size() < kFreezeFrameMinBytes) {
        return Error::protocol(
            "Not a freeze-frame reply (expected 0x52, at least 20 bytes): " +
            std::to_string(reply.size()) + " bytes");
    }

    // Reject the reply if the literal 0x04 snapshot terminator before the echoed DTC code is missing,
    // so a garbled >= 20-byte 0x52 frame can never fabricate a code/mileage/RPM reading.
    const std::size_t marker_offset = reply.size() - kFreezeFrameTailBytes;
    MED9_TRY(marker, proto::read_u8(reply, marker_offset));
    if (marker != kFreezeFrameTerminator) {
        return Error::protocol(
            "Malformed freeze-frame: expected 0x04 snapshot terminator at offset " +
            std::to_string(marker_offset) + ", got 0x" + format_hex_byte(marker));
    }

    // Layout (capture-proven on MED9.1):
    // [0]=52  [1..3]=00 6C  [3]=01  [4]=status  [5]=priority  [6]=frequency  [7]=reset_counter
    // [8..11]=mileage BE24  [11]=time_indication  [12..14]=date (FAT u16)  [14..17]=time (FAT u24)
    // [17 .. len-3]=N x [type, a, b] measuring triples  [len-3]=04  [len-2..len]=DTC code BE16
    MED9_TRY(status, proto::read_u8(reply, 4U));
    MED9_TRY(priority, proto::read_u8(reply, 5U));
    MED9_TRY(frequency, proto::read_u8(reply, 6U));
    MED9_TRY(reset_counter, proto::read_u8(reply, 7U));
    MED9_TRY(mileage_km, read_be24(reply, 8U));
    MED9_TRY(time_indication, proto::read_u8(reply, 11U));
    MED9_TRY(date_word, proto::read_be16(reply, 12U));
    MED9_TRY(time_word, read_be24(reply, 14U));
    MED9_TRY(code16, proto::read_be16(reply, reply.size() - 2U));

    FreezeFrame ff;
    ff.status = status;
    ff.status_bits = format_bits8(status);
    ff.priority = priority;
    ff.frequency = frequency;
    ff.reset_counter = reset_counter;
    ff.mileage_km = mileage_km;
    ff.time_indication = time_indication;
    ff.date = format_freeze_date(date_word);
    ff.time = format_freeze_time(time_word);
    ff.code16 = code16;

    const std::span<const std::uint8_t> triples =
        reply.subspan(kFreezeFrameTriplesStart, marker_offset - kFreezeFrameTriplesStart);
    std::size_t i = 0U;
    while (i + 3U <= triples.size()) {
        MED9_TRY(raw_type, proto::read_u8(triples, i));
        MED9_TRY(a, proto::read_u8(triples, i + 1U));
        MED9_TRY(b, proto::read_u8(triples, i + 2U));

        diag::MeasuringField field = diag::decode_field(raw_type, a, b);
        const std::string_view label_sv = diag::default_label(field.raw_type);
        ff.measurements.push_back(FreezeField{
            std::string{label_sv.data(), label_sv.size()},
            std::move(field),
        });
        i += 3U;
    }

    return ff;
}

std::vector<std::string> format_freeze_frame_lines(
    const FreezeFrame& ff,
    const diag::DiagCatalog* catalog) {
    const std::string bits =
        (ff.status_bits.size() == 8U) ? ff.status_bits : format_bits8(ff.status);

    std::vector<std::string> lines;
    lines.reserve(9U + (ff.measurements.empty() ? 0U : (2U + ff.measurements.size())));
    lines.emplace_back("Freeze Frame:");
    lines.push_back("    Fault Status: " + bits);
    lines.push_back("    Fault Priority: " + std::to_string(static_cast<unsigned int>(ff.priority)));
    lines.push_back("    Fault Frequency: " + std::to_string(static_cast<unsigned int>(ff.frequency)));
    lines.push_back("    Reset counter: " + std::to_string(static_cast<unsigned int>(ff.reset_counter)));
    lines.push_back("    Mileage: " + std::to_string(ff.mileage_km) + " km");
    lines.push_back(
        "    Time Indication: " + std::to_string(static_cast<unsigned int>(ff.time_indication)));
    lines.push_back("    Date: " + ff.date);
    lines.push_back("    Time: " + ff.time);

    if (!ff.measurements.empty()) {
        lines.emplace_back();
        lines.emplace_back("Freeze Frame:");
        for (const FreezeField& m : ff.measurements) {
            lines.push_back(
                "    " + m.label + ": " + format_freeze_measurement(m.field, catalog));
        }
    }

    return lines;
}

std::string format_freeze_frame(
    const FreezeFrame& ff,
    const diag::DiagCatalog* catalog) {
    const std::vector<std::string> lines = format_freeze_frame_lines(ff, catalog);
    std::string out;
    for (const std::string& line : lines) {
        out.append(line);
        out.push_back('\n');
    }
    return out;
}

Result<std::vector<FaultCode>> read_faults(
    diag::DiagSession& session,
    const diag::DiagCatalog* catalog) {
    MED9_TRY_DONE(session.reconnect("read fault codes"));
    const auto req = read_faults_request();
    MED9_TRY(reply, session.exchange(req, kReadDtcsPositiveSid, "read fault codes", kFaultsDeadlineSec));
    return parse_faults_reply(reply, catalog);
}

Result<FreezeFrame> read_freeze_frame(
    diag::DiagSession& session,
    std::uint16_t code16) {
    MED9_TRY_DONE(session.reconnect("read freeze frame"));
    const auto req = freeze_frame_request(code16);
    MED9_TRY(
        reply,
        session.exchange(req, kFreezeFramePositiveSid, "read freeze frame", kFaultsDeadlineSec));
    return parse_freeze_frame(reply);
}

Result<ClearFaultsReport> clear_faults_and_reread(
    diag::DiagSession& session,
    const diag::DiagCatalog* catalog) {
    MED9_TRY_DONE(session.reconnect("clear fault codes"));

    // 1. Send `14 FF 00` (from src/faults/private/clear_wire.hpp) and require `0x54` positive reply.
    //    `DiagSession::exchange` transparently handles `7F 14 78` (responsePending) before `54`.
    const auto clear_req = detail::clear_dtcs_request();
    MED9_TRY(
        clear_reply,
        session.exchange(
            clear_req,
            detail::kClearDtcsPositiveSid,
            "clear fault codes",
            kFaultsDeadlineSec));
    (void)clear_reply;

    // 2. Atomically re-read fault codes on the same open channel so the caller never mistakes
    //    stale faults or a failed re-read for a clean ECU.
    ClearFaultsReport report;
    report.cleared = true;

    const auto reread_req = read_faults_request();
    auto reread_reply = session.exchange(
        reread_req,
        kReadDtcsPositiveSid,
        "re-read fault codes",
        kFaultsDeadlineSec);
    if (!reread_reply.ok()) {
        report.reread_ok = false;
        report.reread_error = reread_reply.error().message;
        return report;
    }

    auto parsed = parse_faults_reply(reread_reply.value(), catalog);
    if (!parsed.ok()) {
        report.reread_ok = false;
        report.reread_error = parsed.error().message;
        return report;
    }

    report.reread_ok = true;
    report.remaining = std::move(parsed).value();
    return report;
}

} // namespace med9::faults
