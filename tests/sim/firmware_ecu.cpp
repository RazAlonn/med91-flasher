#include "sim/firmware_ecu.hpp"

#include "checksum.hpp"
#include "flash/private/coderobert.hpp"
#include "flash/private/wire.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <cstdio>

namespace med9::test {

namespace {

inline constexpr std::uint8_t kNrcGeneralReject = 0x10U;
inline constexpr std::uint8_t kNrcServiceNotSupported = 0x11U;
inline constexpr std::uint8_t kNrcSubfuncNotSupported = 0x12U;
inline constexpr std::uint8_t kNrcConditionsNotCorrect = 0x22U;
inline constexpr std::uint8_t kNrcRequestOutOfRange = 0x31U;
inline constexpr std::uint8_t kNrcSecurityDenied = 0x33U;
inline constexpr std::uint8_t kNrcInvalidKey = 0x35U;
inline constexpr std::uint8_t kNrcChecksumMismatch = 0x40U;
inline constexpr std::uint8_t kNrcBadFormat = 0x41U;
inline constexpr std::uint8_t kNrcBadRange = 0x42U;
inline constexpr std::uint8_t kNrcResponsePending = 0x78U;

// Firmware 0x88A44: the exact 5 blocks the MED9.1 programming engine accepts.
// Boot block 0x000000..0x01FFFF is never on this list.
bool range_allowed(std::size_t start, std::size_t end) noexcept {
    return (start == 0x020000U && end == 0x07FFFFU) ||
           (start == 0x0A0000U && end == 0x1BFFFFU) ||
           (start == 0x080000U && end == 0x09FFFFU) ||
           (start == 0x1F0000U && end == 0x1FFFFFU) ||
           (start == 0x1C0000U && end == 0x1EFFFFU);
}

// Firmware 0x888C8 / 0x88BCC: OS descriptor block stages into cal sectors 1-2.
std::pair<std::size_t, std::size_t> remap_range(std::size_t start, std::size_t end) noexcept {
    if (start == 0x080000U && end == 0x09FFFFU) {
        return {0x1C0000U, 0x1DFFFFU};
    }
    return {start, end};
}

std::string hex2(std::span<const std::uint8_t> msg) {
    std::string out;
    const std::size_t n = std::min<std::size_t>(msg.size(), 2U);
    char buf[4] = {};
    for (std::size_t i = 0U; i < n; ++i) {
        std::snprintf(buf, sizeof(buf), "%02x", static_cast<unsigned int>(msg[i]));
        out.append(buf);
    }
    return out;
}

std::uint32_t read_u24_be(std::span<const std::uint8_t> msg, std::size_t off) noexcept {
    return (static_cast<std::uint32_t>(msg[off]) << 16U) |
           (static_cast<std::uint32_t>(msg[off + 1U]) << 8U) |
           static_cast<std::uint32_t>(msg[off + 2U]);
}

bool starts_with_2(std::span<const std::uint8_t> msg, std::uint8_t b0, std::uint8_t b1) noexcept {
    return msg.size() >= 2U && msg[0] == b0 && msg[1] == b1;
}

Bytes default_part_bytes() {
    constexpr std::string_view kDefaultPart = "1K0907115J 0261S02331";
    Bytes out;
    out.reserve(kDefaultPart.size());
    for (const char ch : kDefaultPart) {
        out.push_back(static_cast<std::uint8_t>(ch));
    }
    return out;
}

std::uint8_t saturating_inc(std::uint8_t v) noexcept {
    return (v == 0xFFU) ? 0xFFU : static_cast<std::uint8_t>(v + 1U);
}

} // namespace

FirmwareEcu::FirmwareEcu()
    : FirmwareEcu(default_part_bytes(), 0x12345678U, std::nullopt) {}

FirmwareEcu::FirmwareEcu(Bytes part_bytes, std::uint32_t seed_val, std::optional<Bytes> flash_image)
    : part(std::move(part_bytes)),
      seed(seed_val),
      flash(flash_image.has_value() ? std::move(*flash_image) : Bytes(flash::wire::kBinSize, 0x00U)) {}

void FirmwareEcu::simulate_app_boot() noexcept {
    in_programming_engine_ = degrade_flag_;
    erase_done_ = false;
    sec_ = false;
    seed_requested_ = false;
    xfer_fsm_ = 0U;
    flag_set_this_session_ = false;
    finalize_counter_ = 0U;
    check_result_.reset();
}

Bytes FirmwareEcu::nrc(std::uint8_t sid, std::uint8_t code) {
    return Bytes{0x7FU, sid, code};
}

Bytes FirmwareEcu::respond(std::span<const std::uint8_t> msg) {
    if (msg.empty()) {
        return {};
    }
    const std::uint8_t sid = msg[0];
    const std::optional<std::uint8_t> sub =
        (msg.size() > 1U) ? std::optional<std::uint8_t>{msg[1]} : std::nullopt;

    if (nrc_for.has_value() && nrc_for->first == sid) {
        return nrc(sid, nrc_for->second);
    }

    // ReadEcuIdentification (0x1A).
    if (sid == 0x1AU) {
        if (sub == std::optional<std::uint8_t>{0x9CU}) {
            const std::uint8_t status = degrade_flag_ ? 0x80U : 0x00U;
            return Bytes{0x5AU, 0x9CU, status, attempts_, finalized_count_, 0x00U};
        }
        Bytes r{0x5AU, sub.value_or(0x00U)};
        r.insert(r.end(), part.begin(), part.end());
        return r;
    }

    // TesterPresent (0x3E).
    if (sid == 0x3EU) {
        return Bytes{0x7EU, sub.value_or(0x01U)};
    }

    // SecurityAccess requestSeed (0x27 01).
    if (sid == 0x27U && sub == std::optional<std::uint8_t>{0x01U}) {
        seed_requested_ = true;
        const std::uint32_t s = sec_ ? 0U : seed;
        Bytes r{0x67U, 0x01U};
        proto::append_be32(r, s);
        if (short_seed) {
            r.resize(3U);
        }
        return r;
    }

    // SecurityAccess sendKey (0x27 02).
    if (sid == 0x27U && sub == std::optional<std::uint8_t>{0x02U}) {
        if (!seed_requested_ || msg.size() < 6U) {
            return nrc(0x27U, kNrcServiceNotSupported);
        }
        const auto key_res = proto::read_be32(msg, 2U);
        if (!key_res.ok()) {
            return nrc(0x27U, kNrcServiceNotSupported);
        }
        if (key_res.value() == flash::wire::sa2_key(seed)) {
            sec_ = true;
            seed_requested_ = false;
            flag_set_this_session_ = false;
            finalize_counter_ = 0U;
            event_log.emplace_back("  0x27 02 key OK -> security UNLOCKED");
            return Bytes{0x67U, 0x02U, 0x34U};
        }
        sec_ = false;
        seed_requested_ = false;
        return nrc(0x27U, kNrcInvalidKey);
    }

    // StartDiagnosticSession -> programming (0x10 85).
    if (sid == 0x10U && sub == std::optional<std::uint8_t>{0x85U}) {
        if (!in_programming_engine_ && !sec_) {
            return nrc(0x10U, kNrcSecurityDenied);
        }
        in_programming_engine_ = true;
        sec_ = false;
        channel_dead_ = true;
        erase_done_ = false;
        event_log.emplace_back("  10 85 accepted -> programming engine, locked, new channel needed");
        return Bytes{0x50U, 0x85U};
    }
    if (sid == 0x10U) {
        return Bytes{0x50U, sub.value_or(0x00U)};
    }

    // Erase routine 0x31 C4.
    if (sid == 0x31U && sub == std::optional<std::uint8_t>{0xC4U}) {
        if (!sec_) {
            return nrc(0x31U, kNrcSecurityDenied);
        }
        if (!in_programming_engine_) {
            return nrc(0x31U, kNrcConditionsNotCorrect);
        }
        if (msg.size() != 2U + 3U + 3U + flash::wire::kEraseTail.size()) {
            return nrc(0x31U, kNrcSubfuncNotSupported);
        }
        const std::size_t raw_start = static_cast<std::size_t>(read_u24_be(msg, 2U));
        const std::size_t raw_end = static_cast<std::size_t>(read_u24_be(msg, 5U));
        if (!range_allowed(raw_start, raw_end)) {
            return nrc(0x31U, kNrcBadRange);
        }
        const auto tail = msg.subspan(8U);
        const bool tail_all_zero = std::all_of(tail.begin(), tail.end(), [](std::uint8_t b) {
            return b == 0U;
        });
        if (tail_all_zero) {
            return nrc(0x31U, kNrcSecurityDenied);
        }
        if (!flag_set_this_session_) {
            flag_set_this_session_ = true;
            degrade_flag_ = true;
            attempts_ = saturating_inc(attempts_);
        }
        const auto [start, end] = remap_range(raw_start, raw_end);
        erased_regions.emplace_back(start, end);
        if (end < flash.size()) {
            for (std::size_t idx = start; idx <= end; ++idx) {
                flash.at(idx) = 0xFFU;
            }
        }
        erase_done_ = true;
        char buf[80] = {};
        std::snprintf(
            buf,
            sizeof(buf),
            "  31 C4 erase ACCEPTED 0x%06X..0x%06X",
            static_cast<unsigned int>(start),
            static_cast<unsigned int>(end));
        event_log.emplace_back(buf);
        if (erase_resets) {
            channel_dead_ = true;
            dead_setups_ = dead_setups_after_erase;
            event_log.emplace_back("  (erase_resets: channel drop during erase, ECU keeps erasing)");
        }
        return Bytes{0x71U, 0xC4U, 0x05U};
    }

    // Checksum routine 0x31 C5.
    if (sid == 0x31U && sub == std::optional<std::uint8_t>{0xC5U}) {
        if (c5_request_nrc.has_value()) {
            return nrc(0x31U, *c5_request_nrc);
        }
        if (!sec_) {
            return nrc(0x31U, kNrcSecurityDenied);
        }
        if (!in_programming_engine_) {
            return nrc(0x31U, kNrcConditionsNotCorrect);
        }
        if (msg.size() != 10U) {
            return nrc(0x31U, kNrcGeneralReject);
        }
        const std::size_t raw_start = static_cast<std::size_t>(read_u24_be(msg, 2U));
        const std::size_t raw_end = static_cast<std::size_t>(read_u24_be(msg, 5U));
        if (!range_allowed(raw_start, raw_end)) {
            return nrc(0x31U, kNrcConditionsNotCorrect);
        }
        const auto [start, end] = remap_range(raw_start, raw_end);
        const auto sent_res = proto::read_be16(msg, 8U);
        if (!sent_res.ok() || end >= flash.size() || start > end) {
            return nrc(0x31U, kNrcGeneralReject);
        }
        const std::span<const std::uint8_t> region_slice{flash.data() + start, (end - start) + 1U};
        const bool crc_ok = proto::region_checksum16(region_slice) == sent_res.value();
        check_result_ = crc_ok && !force_c5_fail;
        return Bytes{0x71U, 0xC5U};
    }

    // RequestRoutineResults (0x33).
    if (sid == 0x33U) {
        const std::uint8_t rid = sub.value_or(0x00U);
        if (!in_programming_engine_) {
            return nrc(0x33U, kNrcConditionsNotCorrect);
        }
        if (rid == 0xC5U) {
            if (abort_on_c5_result && abort_hook != nullptr) {
                abort_hook->store(true, std::memory_order_seq_cst);
            }
            if (force_c5_silent) {
                return {};
            }
            if (c5_silent_after_results.has_value() && c5_results_served_ >= *c5_silent_after_results) {
                return {};
            }
            if (!sec_) {
                return nrc(0x33U, kNrcSecurityDenied);
            }
            const bool failing =
                c5_fail_after_results.has_value() && c5_results_served_ >= *c5_fail_after_results;
            ++c5_results_served_;

            if (!check_result_.has_value()) {
                return nrc(0x33U, kNrcGeneralReject);
            }
            const bool ok_res = *check_result_;
            check_result_.reset();
            if (ok_res && !failing) {
                if (finalize_counter_ == 4U) {
                    degrade_flag_ = false;
                    finalized_count_ = saturating_inc(finalized_count_);
                } else {
                    ++finalize_counter_;
                }
                return Bytes{0x73U, 0xC5U, 0x00U};
            }
            finalize_counter_ = 0U;
            return nrc(0x33U, kNrcChecksumMismatch);
        }
        if (rid == 0xC4U) {
            ++c4_result_polls;
            if (force_c4_poll_silent) {
                return {};
            }
            if (!sec_) {
                return nrc(0x33U, kNrcSecurityDenied);
            }
            if (!erase_done_) {
                return nrc(0x33U, kNrcConditionsNotCorrect);
            }
            if (c4_result_reply.has_value()) {
                return *c4_result_reply;
            }
            return Bytes{0x73U, 0xC4U, 0x00U};
        }
        return Bytes{0x73U, rid, 0x00U};
    }

    // RequestDownload (0x34): 34 <addr24> <fmt=0x11> <size24>.
    if (sid == 0x34U) {
        if (!in_programming_engine_) {
            return nrc(0x34U, kNrcServiceNotSupported);
        }
        if (msg.size() != 8U) {
            return nrc(0x34U, kNrcGeneralReject);
        }
        if (!sec_) {
            return nrc(0x34U, kNrcSecurityDenied);
        }
        if (xfer_fsm_ != 0U) {
            return nrc(0x34U, kNrcChecksumMismatch);
        }
        const std::size_t raw_start = static_cast<std::size_t>(read_u24_be(msg, 1U));
        const std::size_t size = static_cast<std::size_t>(read_u24_be(msg, 5U));
        if (size == 0U || !range_allowed(raw_start, raw_start + size - 1U)) {
            return nrc(0x34U, kNrcBadRange);
        }
        if (msg[4] == 0x00U) {
            return nrc(0x34U, kNrcChecksumMismatch);
        }
        if (msg[4] != 0x11U) {
            return nrc(0x34U, kNrcBadFormat);
        }
        const auto [start, remapped_end] = remap_range(raw_start, raw_start + size - 1U);
        (void)remapped_end;
        download_start = start;
        download_end_ = start + size;
        written.clear();
        xfer_fsm_ = 0x11U;
        return Bytes{0x74U, 0xF5U};
    }

    // TransferData (0x36).
    if (sid == 0x36U) {
        if (!sec_) {
            return nrc(0x36U, kNrcSecurityDenied);
        }
        if (xfer_fsm_ != 0x11U && xfer_fsm_ != 0x22U) {
            return nrc(0x36U, kNrcConditionsNotCorrect);
        }
        const auto payload = msg.subspan(1U);
        written.insert(written.end(), payload.begin(), payload.end());
        xfer_fsm_ = 0x22U;
        return Bytes{0x76U};
    }

    // RequestTransferExit (0x37).
    if (sid == 0x37U) {
        if (!sec_) {
            return nrc(0x37U, kNrcSecurityDenied);
        }
        if (msg.size() != 1U) {
            return nrc(0x37U, kNrcSubfuncNotSupported);
        }
        if (xfer_fsm_ == 0U) {
            return nrc(0x37U, kNrcConditionsNotCorrect);
        }
        const Bytes data = flash::coderobert::unwrap_payload(written);
        xfer_fsm_ = 0U;
        if (!download_start.has_value() || !download_end_.has_value()) {
            return nrc(0x37U, kNrcConditionsNotCorrect);
        }
        const std::size_t ds = *download_start;
        const std::size_t de = *download_end_;
        if (data.empty() || ds + data.size() > de || de > flash.size()) {
            return nrc(0x37U, kNrcGeneralReject);
        }
        std::copy(data.begin(), data.end(), flash.begin() + static_cast<std::ptrdiff_t>(ds));
        return Bytes{0x77U};
    }

    if (sid == 0x20U) {
        return Bytes{0x60U};
    }
    if (sid == 0x82U) {
        return Bytes{0xC2U};
    }

    // ReadDataByLocalIdentifier (0x21 <group>): default-session measuring blocks.
    if (sid == 0x21U) {
        const std::uint8_t group = sub.value_or(0x00U);
        if (std::find(measuring_nrc_groups.begin(), measuring_nrc_groups.end(), group) !=
            measuring_nrc_groups.end()) {
            return nrc(0x21U, kNrcRequestOutOfRange);
        }
        return Bytes{0x61U, group, 0x01U, 0x7DU, 0x20U, 0x05U, 0x3CU, 0x7EU};
    }

    // AccessTimingParameters (0x83): fast timing read/set.
    if (sid == 0x83U && !reject_fast_timing) {
        if (sub == std::optional<std::uint8_t>{0x00U}) {
            return Bytes{0xC3U, 0x00U, 0x02U, 0x01U, 0x6EU, 0x14U, 0x0AU};
        }
        if (sub == std::optional<std::uint8_t>{0x03U}) {
            return Bytes{0xC3U, 0x03U};
        }
    }

    // readDTCByStatus (0x18).
    if (sid == 0x18U) {
        return Bytes{0x58U, 0x02U, 0x04U, 0x20U, 0x21U, 0x01U, 0x30U, 0x20U};
    }

    // clearDiagnosticInformation (0x14).
    if (sid == 0x14U) {
        return Bytes{0x54U};
    }

    // readFreezeFrameData (0x12).
    if (sid == 0x12U) {
        static constexpr std::array<std::uint8_t, 5> kP3019Req = {0x12U, 0x00U, 0x04U, 0x30U, 0x19U};
        if (msg.size() == kP3019Req.size() &&
            std::equal(msg.begin(), msg.end(), kP3019Req.begin())) {
            return Bytes(kFreezeFrameP3019.begin(), kFreezeFrameP3019.end());
        }
        return nrc(0x12U, kNrcRequestOutOfRange);
    }

    return nrc(sid, kNrcServiceNotSupported);
}

Result<ChannelInfo> FirmwareEcu::channel_setup() {
    ++channel_setup_calls;
    if (abort_on_channel_setup != 0U && channel_setup_calls == abort_on_channel_setup) {
        if (abort_hook != nullptr) {
            abort_hook->store(true, std::memory_order_seq_cst);
            event_log.emplace_back("  [test] operator abort requested during channel setup");
        }
    }
    if (channel_setup_device_open_fail) {
        event_log.emplace_back("TP2.0 channel_setup -> [test] DeviceOpen failure");
        return Error::device_open("sim: injected DeviceOpen failure (cable not connected)");
    }
    if (channel_setup_failures > 0U) {
        --channel_setup_failures;
        event_log.emplace_back("TP2.0 channel_setup -> [test] injected Link failure");
        return Error::link("sim: injected channel setup failure");
    }

    // A fresh TP2.0 channel starts locked. Programming-engine state and degrade flag survive.
    sec_ = false;
    seed_requested_ = false;
    pending_.reset();
    channel_open_ = true;
    channel_dead_ = false;
    ++channel_generation;
    if (dead_setups_ > 0U) {
        --dead_setups_;
        channel_dead_ = true;
        event_log.emplace_back(
            "TP2.0 channel_setup -> [test] reported Ok, but the channel carries no traffic");
    }
    event_log.push_back(
        "TP2.0 channel_setup -> generation " + std::to_string(channel_generation) +
        " (rx=0x300 tx=0x740); locked");
    return ChannelInfo{0x740U, 0x300U, channel_generation};
}

Bytes FirmwareEcu::send(std::span<const std::uint8_t> kwp_msg) {
    ++send_count_;
    if (abort_on_send != 0U && send_count_ == abort_on_send && abort_hook != nullptr) {
        abort_hook->store(true, std::memory_order_seq_cst);
        event_log.push_back("  [test] operator abort requested at send #" + std::to_string(send_count_));
    }
    if (drop_on_send != 0U && send_count_ == drop_on_send) {
        channel_dead_ = true;
        event_log.push_back("  [test] injected channel drop on send #" + std::to_string(send_count_));
        return {};
    }
    if (!channel_open_ || channel_dead_) {
        event_log.push_back("  send " + hex2(kwp_msg) + " -> (no response: channel down)");
        return {};
    }
    if (starts_with_2(kwp_msg, 0x31U, 0xC4U) && !erase_request_script.empty()) {
        Bytes scripted = std::move(erase_request_script.front());
        erase_request_script.pop_front();
        if (scripted_erase_ran > 0U) {
            --scripted_erase_ran;
            (void)respond(kwp_msg);
        }
        event_log.push_back("  [test] scripted 31 C4 reply " + hex2(scripted));
        return scripted;
    }
    const bool abort_now =
        (abort_on_erase_request && starts_with_2(kwp_msg, 0x31U, 0xC4U)) ||
        (abort_on_c5_request && starts_with_2(kwp_msg, 0x31U, 0xC5U));
    if (abort_now && abort_hook != nullptr) {
        abort_hook->store(true, std::memory_order_seq_cst);
        event_log.push_back("  [test] operator abort requested on " + hex2(kwp_msg));
    }
    const bool is_1085 = starts_with_2(kwp_msg, 0x10U, 0x85U);
    if (is_1085 && abort_on_10_85 && abort_hook != nullptr) {
        abort_hook->store(true, std::memory_order_seq_cst);
        event_log.emplace_back("  [test] operator abort requested during 10 85");
    }

    Bytes real = respond(kwp_msg);

    if (!kwp_msg.empty() && kwp_msg[0] == 0x21U && stale_measuring_reply.has_value()) {
        Bytes stale = std::move(*stale_measuring_reply);
        stale_measuring_reply.reset();
        event_log.push_back("  [test] stale measuring reply served for " + hex2(kwp_msg));
        pending_ = std::move(real);
        return stale;
    }

    const bool pends =
        (pending_on_long_ops &&
         (starts_with_2(kwp_msg, 0x31U, 0xC4U) || starts_with_2(kwp_msg, 0x31U, 0xC5U))) ||
        ((pending_on_10_85 || framed_pending_on_10_85) && is_1085);
    if (pends && (real.empty() || real.at(0) != 0x7FU)) {
        pending_ = std::move(real);
        if (framed_pending_on_10_85 && is_1085) {
            // Car-observed KWP 80 LL framing around 7F 10 78.
            return Bytes{0x80U, 0x03U, 0x7FU, 0x10U, kNrcResponsePending};
        }
        return Bytes{0x7FU, kwp_msg[0], kNrcResponsePending};
    }
    return real;
}

Bytes FirmwareEcu::recv() {
    if (!pending_.has_value()) {
        return {};
    }
    Bytes out = std::move(*pending_);
    pending_.reset();
    return out;
}

void FirmwareEcu::keep_alive() {
    ++keep_alive_calls;
}

void FirmwareEcu::set_fast_poll(bool on) {
    fast_poll_calls.push_back(on);
}

VoltageReading FirmwareEcu::read_voltage() {
    if (voltage_read_fails) {
        return VoltageReading::read_failed("sim: voltage read failed on the open handle");
    }
    if (voltage_mv.has_value()) {
        return VoltageReading::from_millivolts(*voltage_mv);
    }
    return VoltageReading::unavailable("sim: no voltage sensor");
}

void FirmwareEcu::close() noexcept {
    channel_open_ = false;
    pending_.reset();
}

Bytes make_valid_bin() {
    Bytes bin(flash::wire::kBinSize, 0x00U);
    for (std::size_t i = 0x1C0000U; i < 0x1C2000U; ++i) {
        bin.at(i) = static_cast<std::uint8_t>(i & 0xFFU);
    }
    constexpr std::size_t kDescOff = 0x1C3400U;
    constexpr std::uint32_t kStart = 0x1C0000U;
    constexpr std::uint32_t kEnd = 0x1C1FFFU;
    (void)proto::write_be32(bin, kDescOff, kStart).ok();
    (void)proto::write_be32(bin, kDescOff + 4U, kEnd).ok();
    const std::uint32_t ck = flash::checksum::checksum_range(bin, kStart, kEnd);
    (void)proto::write_be32(bin, kDescOff + 8U, ck).ok();
    (void)proto::write_be32(bin, kDescOff + 12U, ~ck).ok();
    return bin;
}

Bytes make_valid_bin_with_pn(std::string_view part_number) {
    Bytes bin = make_valid_bin();
    constexpr std::size_t kOff = 0x1C0080U;
    bin.at(kOff) = 0x00U;
    for (std::size_t i = 0U; i < part_number.size(); ++i) {
        bin.at(kOff + 1U + i) = static_cast<std::uint8_t>(part_number[i]);
    }
    bin.at(kOff + 1U + part_number.size()) = 0x00U;
    return bin;
}

} // namespace med9::test
