#include "openport_tp20.hpp"
#include "capture.hpp"
#include "private/j2534.hpp"
#include "private/openport_test_hooks.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace med9 {
namespace {

namespace lp = med9::link_private;

// VW TP2.0 protocol constants.
constexpr std::uint32_t kTpBroadcastId = 0x200U;
constexpr std::uint32_t kMaxStdCanId = 0x7FFU;
constexpr std::uint8_t kMaxBlockSize = 0x0FU; // TP2.0 sequence numbers are 4-bit (0..15).
constexpr std::uint8_t kTpOpSetup = 0xC0U;
constexpr std::uint8_t kTpOpSetupOk = 0xD0U;
constexpr std::uint8_t kTpOpParamReq = 0xA0U;
constexpr std::uint8_t kTpOpParamResp = 0xA1U;
constexpr std::uint8_t kTpOpChanTest = 0xA3U;
constexpr std::uint8_t kTpOpBreak = 0xA4U;
constexpr std::uint8_t kTpOpDisconnect = 0xA8U;
constexpr std::uint8_t kTpDataBlockLast = 0x0U;
constexpr std::uint8_t kTpDataLastAck = 0x1U;
constexpr std::uint8_t kTpDataMore = 0x2U;
constexpr std::uint8_t kTpDataLastNoAck = 0x3U;
constexpr std::uint8_t kTpAckNotReady = 0x9U;
constexpr std::uint8_t kTpAckReady = 0xBU;

// Car-proven 0xA0 param request timing for 1K8907115F MED9.1:
// block_size=0x0F, T1=0xCA, T2=0xFF, T3=0x05 (0.5 ms), T4=0xFF.
constexpr std::array<std::uint8_t, 6> kTpParams = {
    kTpOpParamReq, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU
};

constexpr double kTSetupRetry = 0.005;
constexpr double kNegotiateTimeout = 0.1;
constexpr std::uint32_t kNegotiateReadMs = 50U;
constexpr std::uint32_t kPeriodicC0Ms = 5U; // J2534-1 spec floor; proven armed on-car.
constexpr double kBringupTotal = 12.0;
constexpr std::uint32_t kHostAttemptMs = 200U;
constexpr double kAckTimeout = 1.0;
constexpr double kAckHardCapS = 30.0;
constexpr std::uint32_t kRecvTimeoutMs = 1000U;
constexpr double kPollReadS = 0.9;
constexpr double kKeepaliveInterval = 0.4;
constexpr std::uint32_t kPollReadGranMs = 150U;
constexpr std::uint32_t kAbortReadSliceMs = 20U;
constexpr double kAbortSleepSliceS = 0.020;

// ECU T3 clamp bounds (logged for evidence; TX pacing floor is kMinFrameSpacing = 0.5 ms).
constexpr double kT3Floor = 0.0005;
constexpr double kT3Ceil = 0.020;
constexpr double kT3Default = 0.005;
constexpr double kMinFrameSpacing = 0.0005;

enum class CtrlFrame {
    NotControl,
    Handled,
    Disconnected,
};

enum class AckWait {
    Acked,
    NoAck,
    GiveUp,
};

enum class NegotiateOutcome {
    Locked,
    TimedOut,
};

const char* ack_wait_name(AckWait outcome) noexcept {
    switch (outcome) {
        case AckWait::Acked:
            return "Acked";
        case AckWait::NoAck:
            return "NoAck";
        case AckWait::GiveUp:
            return "GiveUp";
    }
    return "Unknown";
}

std::string format_hex(std::span<const std::uint8_t> bytes) {
    std::string out;
    out.reserve(bytes.size() * 3U);
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        if (i > 0U) {
            out.push_back(' ');
        }
        char pair[4] = {};
        (void)std::snprintf(pair, sizeof(pair), "%02X", static_cast<unsigned>(bytes[i]));
        out.append(pair, 2U);
    }
    return out;
}

std::string format_hex_id(std::uint32_t can_id) {
    char buf[16] = {};
    (void)std::snprintf(buf, sizeof(buf), "0x%03X", static_cast<unsigned>(can_id));
    return std::string{buf};
}

double decode_tp_time_impl(std::uint8_t b) noexcept {
    if (b == 0xFFU) {
        return 0.0;
    }
    constexpr std::array<double, 4> kScales = {0.1, 1.0, 10.0, 100.0};
    const std::size_t scale_idx = static_cast<std::size_t>((b >> 6U) & 0x03U);
    const double value = static_cast<double>(b & 0x3FU);
    return (kScales.at(scale_idx) * value) / 1000.0;
}

std::optional<std::size_t> padded_80ll_len_impl(std::span<const std::uint8_t> buf) noexcept {
    if (buf.size() < 2U) {
        return std::nullopt;
    }
    if (buf[0] != 0x80U) {
        return std::nullopt;
    }
    const std::size_t ll = static_cast<std::size_t>(buf[1]);
    if (2U + ll > buf.size()) {
        return std::nullopt;
    }
    const auto tail = buf.subspan(2U + ll);
    const bool all_zero = std::all_of(tail.begin(), tail.end(), [](std::uint8_t b) { return b == 0U; });
    if (!all_zero) {
        return std::nullopt;
    }
    return ll;
}

bool is_truncated_reply_impl(std::span<const std::uint8_t> buf) noexcept {
    if (buf.size() < 2U) {
        return false;
    }
    if (padded_80ll_len_impl(buf).has_value()) {
        return false; // Complete ISO-14230 `80 LL` frame (e.g. `80 03 7F 10 78`), not truncated.
    }
    const auto ln = static_cast<std::size_t>(
        (static_cast<std::uint16_t>(buf[0]) << 8U) | static_cast<std::uint16_t>(buf[1]));
    return 2U + ln > buf.size();
}

} // namespace

struct OpenPortTp20::Impl {
    std::uint8_t dest = OpenPortTp20::kDefaultEcuDest;
    std::string dll_path;
    SteadyClock default_clock;
    Clock* clock = &default_clock;
    std::unique_ptr<lp::J2534Port> port;

    std::uint32_t tx_id = 0U;
    std::uint32_t rx_id = 0x300U;
    std::uint8_t tx_seq = 0U;
    std::uint8_t rx_seq = 0U;
    std::uint8_t block_size = 0x0FU;
    double t3_gap = kT3Default;
    std::uint32_t generation = 0U;
    Bytes last_d0;
    bool fast_poll = false;
    double ack_hard_cap_s = kAckHardCapS;
    bool tp20_ready = false;
    std::optional<Bytes> last_rx_frame;
    const std::atomic<bool>* abort_flag = nullptr;

    [[nodiscard]] bool aborted() const noexcept {
        return abort_flag != nullptr && abort_flag->load(std::memory_order_acquire);
    }

    [[nodiscard]] double now() const {
        return clock->now_sec();
    }

    void sleep(double secs) const {
        if (secs <= 0.0 || aborted()) {
            return;
        }
        if (abort_flag == nullptr || secs <= kAbortSleepSliceS) {
            clock->sleep_sec(secs);
            return;
        }
        const double end = now() + secs;
        while (!aborted()) {
            const double rem = end - now();
            if (rem <= 0.0) {
                break;
            }
            clock->sleep_sec(std::min(rem, kAbortSleepSliceS));
        }
    }

    void mark_channel_disconnected() noexcept {
        tp20_ready = false;
        tx_id = 0U;
        rx_id = 0U;
        tx_seq = 0U;
        rx_seq = 0U;
        last_rx_frame.reset();
    }

    [[nodiscard]] bool channel_up() const noexcept {
        return port != nullptr && tp20_ready && tx_id != 0U;
    }

    Result<std::optional<lp::CanFrame>> read_frame(std::uint32_t timeout_ms) const {
        if (port == nullptr || aborted()) {
            return std::optional<lp::CanFrame>{std::nullopt};
        }
        const std::uint32_t eff_ms =
            (abort_flag != nullptr) ? std::min(timeout_ms, kAbortReadSliceMs) : timeout_ms;
        return port->read_can(eff_ms);
    }

    Done ensure_open() {
        if (port == nullptr) {
            MED9_TRY(opened, lp::open_j2534_port(dll_path));
            port = std::move(opened);
        }
        return ok();
    }

    void apply_params(std::span<const std::uint8_t> d) {
        if (d.size() >= 2U && d[1] != 0U) {
            // Clamp to 15 so a single unacked block can never wrap the 4-bit TP2.0 sequence window.
            block_size = std::clamp<std::uint8_t>(d[1], 1U, kMaxBlockSize);
        } else {
            block_size = kMaxBlockSize;
        }
        if (d.size() >= 5U) {
            const double raw_t3 = decode_tp_time_impl(d[4]);
            char buf[256] = {};
            (void)std::snprintf(
                buf,
                sizeof(buf),
                "0xA1 params raw=[%s] block_size=%u T3_byte=0x%02X decoded=%.4fs -> clamp[%.4f,%.4f]",
                format_hex(d).c_str(),
                static_cast<unsigned>(block_size),
                static_cast<unsigned>(d[4]),
                raw_t3,
                kT3Floor,
                kT3Ceil);
            capture_line(buf);
            if (d[4] == 0xFFU) {
                t3_gap = kT3Default;
            } else {
                t3_gap = std::clamp(raw_t3, kT3Floor, kT3Ceil);
            }
        }
    }

    Result<NegotiateOutcome> negotiate_params() {
        if (aborted()) {
            return Error::aborted("Aborted during TP2.0 parameter negotiation");
        }
        const double t0 = now();
        const double deadline = t0 + kNegotiateTimeout;
        const std::uint32_t primary = tx_id;

        // Send 0xA0 exactly once with zero disk I/O and no clear_rx_buffer in the 0xD0->0xA0 window.
        if (primary != 0U && port != nullptr) {
            const auto wrote = port->write_can(primary, kTpParams, 100U);
            if (!wrote.ok()) {
                return wrote.error();
            }
        }

        while (now() < deadline) {
            if (aborted()) {
                return Error::aborted("Aborted during TP2.0 parameter negotiation");
            }
            const auto got = read_frame(kNegotiateReadMs);
            if (aborted()) {
                return Error::aborted("Aborted during TP2.0 parameter negotiation");
            }
            if (!got.ok()) {
                if (got.error().kind == ErrorKind::DeviceOpen) {
                    return got.error();
                }
                return NegotiateOutcome::TimedOut;
            }
            if (!got.value().has_value()) {
                continue;
            }
            const auto& frame = *got.value();
            const std::span<const std::uint8_t> d{frame.data};
            // Normal direction: ECU answered our 0xA0 with 0xA1 on rx_id.
            if (d.size() >= 6U && d[0] == kTpOpParamResp && frame.can_id == rx_id) {
                apply_params(d);
                char msg[96] = {};
                (void)std::snprintf(msg, sizeof(msg), "0xA1 adopted (normal) %.2fs after 0xA0", now() - t0);
                capture_line(msg);
                return NegotiateOutcome::Locked;
            }
            // Reversed direction: ECU sent us a 0xA0 on rx_id; adopt its params and answer 0xA1.
            if (d.size() >= 6U && d[0] == kTpOpParamReq && frame.can_id == rx_id) {
                apply_params(d);
                std::array<std::uint8_t, 6> a1 = kTpParams;
                a1[0] = kTpOpParamResp;
                if (port != nullptr) {
                    const auto wrote = port->write_can(tx_id, a1, 100U);
                    if (!wrote.ok()) {
                        capture_line("0xA0 reversed: failed to send 0xA1 reply: " + wrote.error().message);
                        return wrote.error();
                    }
                }
                char msg[96] = {};
                (void)std::snprintf(msg, sizeof(msg), "0xA0 adopted (reversed) %.2fs after 0xA0", now() - t0);
                capture_line(msg);
                return NegotiateOutcome::Locked;
            }
        }
        if (aborted()) {
            return Error::aborted("Aborted during TP2.0 parameter negotiation");
        }
        return NegotiateOutcome::TimedOut;
    }

    Result<std::optional<Bytes>> read_setup_reply(std::uint32_t resp_id, bool host) const {
        const auto is_d0 = [resp_id](const lp::CanFrame& frame) -> bool {
            return frame.can_id == resp_id && frame.data.size() >= 6U && frame.data.at(1U) == kTpOpSetupOk;
        };

        if (!host) {
            if (aborted()) {
                return std::optional<Bytes>{std::nullopt};
            }
            MED9_TRY(got, read_frame(kHostAttemptMs));
            if (got.has_value() && is_d0(*got)) {
                return std::optional<Bytes>{std::move(got->data)};
            }
            return std::optional<Bytes>{std::nullopt};
        }

        const double end = now() + (static_cast<double>(kHostAttemptMs) / 1000.0);
        while (!aborted()) {
            const double left_ms = std::ceil((end - now()) * 1000.0);
            if (left_ms < 1.0) {
                return std::optional<Bytes>{std::nullopt};
            }
            const auto clamped_ms = static_cast<std::uint32_t>(std::min(left_ms, static_cast<double>(kHostAttemptMs)));
            MED9_TRY(got, read_frame(clamped_ms));
            if (got.has_value() && is_d0(*got)) {
                return std::optional<Bytes>{std::move(got->data)};
            }
        }
        return std::optional<Bytes>{std::nullopt};
    }

    std::string failure_listen() const {
        const std::uint32_t primary = tx_id;
        const double listen_until = now() + 1.0;
        std::uint32_t raw_total = 0U;
        std::uint32_t echo_total = 0U;
        std::vector<lp::CanFrame> real_seen;

        while (now() < listen_until && !aborted()) {
            if (port == nullptr) {
                break;
            }
            const std::uint32_t raw_timeout_ms = (abort_flag != nullptr) ? kAbortReadSliceMs : 50U;
            const auto got = port->read_raw(raw_timeout_ms);
            if (!got.ok()) {
                break; // Device gone: nothing more to hear.
            }
            if (!got.value().has_value()) {
                continue;
            }
            const auto& frame = *got.value();
            ++raw_total;
            const bool is_content_echo =
                frame.can_id == primary &&
                frame.data.size() == kTpParams.size() &&
                std::equal(kTpParams.begin(), kTpParams.end(), frame.data.begin());
            if (frame.is_tx_echo || is_content_echo) {
                ++echo_total;
                continue;
            }
            const bool already_seen = std::any_of(
                real_seen.begin(),
                real_seen.end(),
                [&](const lp::CanFrame& prev) {
                    return prev.can_id == frame.can_id && prev.data == frame.data;
                });
            if (!already_seen && real_seen.size() < 32U) {
                real_seen.push_back(lp::CanFrame{frame.can_id, frame.data});
            }
        }

        std::string trace;
        if (real_seen.empty()) {
            trace = "NONE non-echo (raw frames seen=" + std::to_string(raw_total) +
                    ", of which TX echoes=" + std::to_string(echo_total) +
                    "). ECU sent nothing after 0xD0.";
        } else {
            trace = "(raw=" + std::to_string(raw_total) + " echoes=" + std::to_string(echo_total) + ") ";
            for (std::size_t i = 0; i < real_seen.size(); ++i) {
                if (i > 0U) {
                    trace.push_back(' ');
                }
                trace += format_hex_id(real_seen.at(i).can_id) + ":[" + format_hex(real_seen.at(i).data) + "]";
            }
        }

        const std::string d0_str = last_d0.empty() ? "(none)" : format_hex(last_d0);
        return "TP2.0 params: no 0xA1/0xA0 from ECU (sent 0xA0 to tx=" + format_hex_id(primary) +
               "). RAW 0xD0 = [" + d0_str + "]. After-0xD0 passive listen: [" + trace + "]";
    }

    void send_ack(std::uint8_t next_seq) {
        rx_seq = static_cast<std::uint8_t>(next_seq & 0x0FU);
        if (port != nullptr) {
            const std::array<std::uint8_t, 1> ack = {
                static_cast<std::uint8_t>((kTpAckReady << 4U) | rx_seq)
            };
            const auto ignored = port->write_can(tx_id, ack, 100U);
            (void)ignored;
        }
    }

    void resend_ack() const {
        if (port != nullptr) {
            const std::array<std::uint8_t, 1> ack = {
                static_cast<std::uint8_t>((kTpAckReady << 4U) | rx_seq)
            };
            const auto ignored = port->write_can(tx_id, ack, 100U);
            (void)ignored;
        }
    }

    Done write_data_frame(std::uint8_t op, std::uint8_t seq, std::span<const std::uint8_t> chunk) const {
        if (aborted()) {
            return Error::aborted("Aborted during TP2.0 data transmit");
        }
        const double t0 = now();
        if (port != nullptr) {
            std::array<std::uint8_t, 8> frame{};
            const std::size_t n = std::min<std::size_t>(chunk.size(), 7U);
            frame[0] = static_cast<std::uint8_t>((op << 4U) | (seq & 0x0FU));
            for (std::size_t k = 0; k < n; ++k) {
                frame.at(1U + k) = chunk[k];
            }
            const auto res = port->write_can(tx_id, std::span<const std::uint8_t>{frame.data(), 1U + n}, 100U);
            if (!res.ok()) {
                char hdr_hex[8] = {};
                (void)std::snprintf(hdr_hex, sizeof(hdr_hex), "%02X", static_cast<unsigned>(frame[0]));
                return Error::link(
                    "write_can of data frame " + std::string{hdr_hex} + " failed: " + res.error().message);
            }
        }
        // Paced by the synchronous write round-trip itself; top up only if faster than 0.5 ms.
        const double spent = now() - t0;
        if (spent < kMinFrameSpacing && !aborted()) {
            sleep(kMinFrameSpacing - spent);
        }
        return ok();
    }

    [[nodiscard]] std::pair<std::uint8_t, std::uint8_t> frame_op_seq(
        std::size_t j,
        std::size_t i,
        std::size_t n,
        std::size_t block_end) const noexcept {
        std::uint8_t op = kTpDataMore;
        if (j + 1U == n) {
            op = kTpDataLastAck;
        } else if (j + 1U == block_end) {
            op = kTpDataBlockLast;
        }
        const auto offset = static_cast<std::uint8_t>((j - i) & 0x0FU);
        const auto seq = static_cast<std::uint8_t>((tx_seq + offset) & 0x0FU);
        return {op, seq};
    }

    Done transmit_block(
        std::span<const std::uint8_t> payload,
        std::size_t i,
        std::size_t n,
        std::size_t block_end) const {
        for (std::size_t j = i; j < block_end; ++j) {
            if (aborted()) {
                return Error::aborted("Aborted during TP2.0 block transmit");
            }
            const std::size_t byte_off = j * 7U;
            const std::size_t byte_len = std::min<std::size_t>(7U, payload.size() - byte_off);
            const auto [op, seq] = frame_op_seq(j, i, n, block_end);
            MED9_TRY_DONE(write_data_frame(op, seq, payload.subspan(byte_off, byte_len)));
        }
        return ok();
    }

    CtrlFrame handle_control_frame(std::span<const std::uint8_t> d) const {
        if (d.empty() || ((d[0] >> 4U) != 0x0AU)) {
            return CtrlFrame::NotControl;
        }
        if (d[0] == kTpOpChanTest) {
            if (port != nullptr) {
                const std::array<std::uint8_t, 1> ka = {kTpOpChanTest};
                const auto ignored = port->write_can(tx_id, ka, 100U);
                (void)ignored;
            }
            return CtrlFrame::Handled;
        }
        if (d[0] == kTpOpDisconnect || d[0] == kTpOpBreak) {
            return CtrlFrame::Disconnected;
        }
        return CtrlFrame::Handled;
    }

    AckWait wait_ack_outcome(std::uint8_t expect_seq) {
        const auto want = static_cast<std::uint8_t>((kTpAckReady << 4U) | (expect_seq & 0x0FU));
        double deadline = now() + kAckTimeout;
        const double hard_cap = now() + ack_hard_cap_s;
        double next_ka = now() + kKeepaliveInterval;

        while (now() < deadline) {
            if (aborted()) {
                return AckWait::GiveUp;
            }
            if (now() >= hard_cap) {
                char msg[128] = {};
                (void)std::snprintf(
                    msg,
                    sizeof(msg),
                    "TP2.0 TX: the ECU kept answering not-ready for %.0f s; giving up on this message",
                    ack_hard_cap_s);
                capture_line(msg);
                return AckWait::GiveUp;
            }
            if (fast_poll && now() >= next_ka) {
                if (port != nullptr) {
                    const std::array<std::uint8_t, 1> ka = {kTpOpChanTest};
                    const auto ignored = port->write_can(tx_id, ka, 100U);
                    (void)ignored;
                }
                next_ka = now() + kKeepaliveInterval;
            }
            const auto got = read_frame(200U);
            if (aborted()) {
                return AckWait::GiveUp;
            }
            if (!got.ok()) {
                char msg[256] = {};
                (void)std::snprintf(
                    msg,
                    sizeof(msg),
                    "TP2.0 TX: %s while waiting for ACK 0x%02X",
                    got.error().message.c_str(),
                    static_cast<unsigned>(want));
                capture_line(msg);
                return AckWait::GiveUp;
            }
            if (!got.value().has_value()) {
                continue;
            }
            const auto& frame = *got.value();
            if (frame.can_id != rx_id || frame.data.empty()) {
                continue;
            }
            const std::uint8_t hdr = frame.data.at(0U);
            if (hdr == want) {
                return AckWait::Acked;
            }
            if ((hdr >> 4U) == kTpAckNotReady) {
                deadline = now() + kAckTimeout;
                continue;
            }
            switch (handle_control_frame(frame.data)) {
                case CtrlFrame::Disconnected:
                    mark_channel_disconnected();
                    return AckWait::GiveUp;
                case CtrlFrame::Handled:
                case CtrlFrame::NotControl:
                    break;
            }
            if ((hdr >> 4U) <= kTpDataLastNoAck) {
                char msg[256] = {};
                (void)std::snprintf(
                    msg,
                    sizeof(msg),
                    "TP2.0 TX: data frame [%s] arrived while waiting for ACK 0x%02X; dropped",
                    format_hex(frame.data).c_str(),
                    static_cast<unsigned>(want));
                capture_line(msg);
            }
        }
        return AckWait::NoAck;
    }

    Bytes recv_internal() {
        if (!channel_up() || aborted()) {
            return {};
        }

        Bytes buf;
        const double first_wait = fast_poll ? kPollReadS : 5.0;
        double deadline = now() + first_wait;
        const double abs_deadline = now() + 30.0;
        std::uint8_t expect = rx_seq;
        const std::uint32_t read_to = fast_poll ? kPollReadGranMs : kRecvTimeoutMs;
        double next_ka = now() + kKeepaliveInterval;

        while (now() < deadline && now() < abs_deadline) {
            if (aborted()) {
                return {};
            }
            if (fast_poll && now() >= next_ka) {
                if (port != nullptr) {
                    const std::array<std::uint8_t, 1> ka = {kTpOpChanTest};
                    const auto ignored = port->write_can(tx_id, ka, 100U);
                    (void)ignored;
                }
                next_ka = now() + kKeepaliveInterval;
            }

            const auto got = read_frame(read_to);
            if (aborted()) {
                return {};
            }
            if (!got.ok()) {
                capture_line("TP2.0 RX: " + got.error().message + "; channel treated as dropped");
                return {};
            }
            if (!got.value().has_value()) {
                continue;
            }

            const auto& frame = *got.value();
            if (frame.can_id != rx_id || frame.data.empty()) {
                continue;
            }

            switch (handle_control_frame(frame.data)) {
                case CtrlFrame::Disconnected:
                    mark_channel_disconnected();
                    return {};
                case CtrlFrame::Handled:
                    next_ka = now() + kKeepaliveInterval;
                    continue;
                case CtrlFrame::NotControl:
                    break;
            }

            const std::uint8_t hdr = frame.data.at(0U);
            const auto op = static_cast<std::uint8_t>(hdr >> 4U);
            const auto seq = static_cast<std::uint8_t>(hdr & 0x0FU);
            if (op > kTpDataLastNoAck) {
                continue; // Stray ACK (0xB) etc.
            }

            if (seq != expect) {
                // Check for a retransmitted last ACK-bearing frame before dropping out-of-order frames
                // so both mid-message lost block ACKs (0x0X) and lost final ACKs (0x1X) recover.
                if (last_rx_frame.has_value() && *last_rx_frame == frame.data) {
                    capture_line(
                        "TP2.0 RX: frame [" + format_hex(frame.data) +
                        "] re-sent by the ECU; ACKed again and dropped");
                    resend_ack();
                }
                continue;
            }

            buf.insert(buf.end(), frame.data.begin() + 1, frame.data.end());
            expect = static_cast<std::uint8_t>((seq + 1U) & 0x0FU);
            deadline = std::min(now() + 5.0, abs_deadline);
            next_ka = now() + kKeepaliveInterval;

            // Commit rx_seq and last_rx_frame only at ACK boundaries (or completed NoAck messages)
            // so a timed-out partial kTpDataMore sequence does not poison deduplication or rx_seq.
            if (op == kTpDataBlockLast || op == kTpDataLastAck) {
                last_rx_frame = frame.data;
                send_ack(expect);
            } else if (op == kTpDataLastNoAck) {
                rx_seq = expect;
                last_rx_frame.reset();
            }
            if (op == kTpDataLastAck || op == kTpDataLastNoAck) {
                if (buf.size() >= 2U) {
                    const auto padded_len = padded_80ll_len_impl(buf);
                    const std::size_t ln = padded_len.has_value()
                        ? *padded_len
                        : static_cast<std::size_t>(
                              (static_cast<std::uint16_t>(buf.at(0U)) << 8U) |
                              static_cast<std::uint16_t>(buf.at(1U)));
                    if (is_truncated_reply_impl(buf)) {
                        capture_line(
                            "  WARNING recv: declared KWP len " + std::to_string(ln) + " > " +
                            std::to_string(buf.size() - 2U) + " reassembled bytes (truncated reply)");
                    }
                    const std::size_t end = std::min<std::size_t>(2U + ln, buf.size());
                    return Bytes(buf.begin() + 2, buf.begin() + static_cast<std::ptrdiff_t>(end));
                }
                return buf;
            }
        }
        return {};
    }

    void close_impl() noexcept {
        try {
            if (port != nullptr && tx_id != 0U) {
                const std::array<std::uint8_t, 1> disc = {kTpOpDisconnect};
                const auto ignored = port->write_can(tx_id, disc, 100U);
                (void)ignored;
            }
            if (port != nullptr) {
                port->close();
                port.reset();
            }
        } catch (...) {
            if (port != nullptr) {
                port->close();
                port.reset();
            }
        }
        // Forget channel state; fast_poll is preserved (caller that enabled it restores it).
        tp20_ready = false;
        tx_id = 0U;
        rx_id = 0x300U;
        tx_seq = 0U;
        rx_seq = 0U;
        block_size = 0x0FU;
        t3_gap = kT3Default;
        last_d0.clear();
        last_rx_frame.reset();
    }
};

OpenPortTp20::OpenPortTp20(std::string dll_path, std::uint8_t dest)
    : impl_(std::make_unique<Impl>()) {
    impl_->dll_path = std::move(dll_path);
    impl_->dest = dest;
}

OpenPortTp20::~OpenPortTp20() {
    close();
}

Result<ChannelInfo> OpenPortTp20::channel_setup() {
    impl_->tp20_ready = false;
    if (impl_->aborted()) {
        return Error::aborted("Aborted during TP2.0 channel setup");
    }
    MED9_TRY_DONE(impl_->ensure_open());

    // Bounded stale-frame drain before 0xC0 (never inside the 0xD0 -> 0xA0 window).
    if (impl_->port != nullptr) {
        for (int i = 0; i < 64; ++i) {
            if (impl_->aborted()) {
                return Error::aborted("Aborted during TP2.0 channel setup");
            }
            const auto drained = impl_->port->read_can(20U);
            if (!drained.ok()) {
                if (drained.error().kind == ErrorKind::DeviceOpen) {
                    const std::string err_msg = "TP2.0 channel setup: " + drained.error().message;
                    close();
                    return Error::device_open(err_msg);
                }
                break;
            }
            if (!drained.value().has_value()) {
                break;
            }
        }
    }

    // Request: [dest, 0xC0, RXlo=0x00, RXhi|valid=0x10, TXlo=0x00, TXhi=0x03, app=0x01]
    const std::array<std::uint8_t, 7> req = {
        impl_->dest, kTpOpSetup, 0x00U, 0x10U, 0x00U, 0x03U, 0x01U
    };
    const std::uint32_t resp_id = kTpBroadcastId + static_cast<std::uint32_t>(impl_->dest);

    const double t_start = impl_->now();
    const double overall = t_start + kBringupTotal;
    std::uint32_t tries = 0U;
    bool saw_d0 = false;

    bool use_periodic = !lp::env_var_is_set(L"MED9_OPENPORT_NO_PERIODIC");
    if (!use_periodic) {
        capture_line("MED9_OPENPORT_NO_PERIODIC set -- periodic on-chip 0xC0 DISABLED (host re-fire loop)");
    }

    std::optional<std::uint32_t> periodic_mid;
    if (use_periodic && impl_->port != nullptr) {
        if (impl_->aborted()) {
            return Error::aborted("Aborted during TP2.0 channel setup");
        }
        const auto per_res = impl_->port->start_periodic(kTpBroadcastId, req, kPeriodicC0Ms);
        if (per_res.ok()) {
            periodic_mid = per_res.value();
            capture_line(
                "periodic 0xC0 ARMED msgID=" + std::to_string(*periodic_mid) +
                " @" + std::to_string(kPeriodicC0Ms) + "ms -- cable re-fires (no host USB per fire)");
        } else if (per_res.error().kind == ErrorKind::DeviceOpen) {
            const std::string err_msg = "TP2.0 channel setup: " + per_res.error().message;
            close();
            return Error::device_open(err_msg);
        } else {
            use_periodic = false;
            capture_line(
                "periodic 0xC0 NOT armed -- start_periodic: " + per_res.error().message +
                " -- using host re-fire loop");
        }
    } else if (use_periodic) {
        use_periodic = false;
    }

    const auto stop_periodic_if_armed = [&]() {
        if (periodic_mid.has_value()) {
            const std::uint32_t mid = *periodic_mid;
            periodic_mid.reset();
            if (impl_->port != nullptr) {
                impl_->port->stop_periodic(mid);
            }
        }
    };

    while (impl_->now() < overall) {
        if (impl_->aborted()) {
            stop_periodic_if_armed();
            return Error::aborted("Aborted during TP2.0 channel setup");
        }

        const bool host = !periodic_mid.has_value();
        if (host) {
            ++tries;
            if (impl_->port != nullptr) {
                const auto wrote = impl_->port->write_can(kTpBroadcastId, req, 100U);
                if (!wrote.ok()) {
                    const ErrorKind err_kind = wrote.error().kind;
                    const std::string err_msg = wrote.error().message;
                    if (err_kind == ErrorKind::DeviceOpen) {
                        close();
                        return Error::device_open(err_msg);
                    }
                    return Error::link(err_msg);
                }
            }
        }

        const auto got = impl_->read_setup_reply(resp_id, host);
        if (!got.ok()) {
            stop_periodic_if_armed();
            capture_line("TP2.0 setup: " + got.error().message + "; closing the dead device");
            const ErrorKind err_kind = got.error().kind;
            const std::string err_msg =
                "TP2.0 channel setup: " + got.error().message + " (the device stopped answering)";
            close();
            if (err_kind == ErrorKind::DeviceOpen) {
                return Error::device_open(err_msg);
            }
            return Error::link(err_msg);
        }
        if (impl_->aborted()) {
            stop_periodic_if_armed();
            return Error::aborted("Aborted during TP2.0 channel setup");
        }

        if (got.value().has_value()) {
            const Bytes& d = *got.value();
            // bytes 2-3 = ECU TX (tester RX); bytes 4-5 = ECU RX (tester TX).
            const std::uint32_t cand_rx =
                (static_cast<std::uint32_t>(d.at(3U) & 0x0FU) << 8U) |
                static_cast<std::uint32_t>(d.at(2U));
            const std::uint32_t cand_tx =
                (static_cast<std::uint32_t>(d.at(5U) & 0x0FU) << 8U) |
                static_cast<std::uint32_t>(d.at(4U));

            const bool valid_ids =
                cand_rx >= 1U && cand_rx <= kMaxStdCanId &&
                cand_tx >= 1U && cand_tx <= kMaxStdCanId &&
                cand_rx != cand_tx;

            if (!valid_ids) {
                capture_line(
                    "TP2.0 setup: ignoring invalid 0xD0 CAN IDs rx_id=" + format_hex_id(cand_rx) +
                    " tx_id=" + format_hex_id(cand_tx) + " raw=[" + format_hex(d) + "]");
            } else {
                saw_d0 = true;
                if (!host) {
                    ++tries;
                }
                impl_->rx_id = cand_rx;
                impl_->tx_id = cand_tx;
                impl_->last_d0 = d;

                const char* mode = host ? "host" : "periodic";
                stop_periodic_if_armed();

                // Timing invariant: zero disk I/O between 0xD0 and 0xA0.
                const auto negotiated = impl_->negotiate_params();
                if (!negotiated.ok()) {
                    const Error err = negotiated.error();
                    if (err.kind == ErrorKind::Aborted) {
                        return err;
                    }
                    if (err.kind == ErrorKind::DeviceOpen) {
                        close();
                        return Error::device_open("TP2.0 channel setup: " + err.message);
                    }
                    return Error::link("TP2.0 channel setup: " + err.message);
                }
                if (negotiated.value() == NegotiateOutcome::Locked) {
                    char msg1[160] = {};
                    (void)std::snprintf(
                        msg1,
                        sizeof(msg1),
                        "0xD0 OK dest=0x%02X resp_id=0x%03X -> rx_id=0x%03X tx_id=0x%03X",
                        static_cast<unsigned>(impl_->dest),
                        static_cast<unsigned>(resp_id),
                        static_cast<unsigned>(impl_->rx_id),
                        static_cast<unsigned>(impl_->tx_id));
                    capture_line(msg1);

                    char msg2[192] = {};
                    (void)std::snprintf(
                        msg2,
                        sizeof(msg2),
                        "0xA1 OK locked rx_id=0x%03X tx_id=0x%03X block_size=%u t3_gap=%.4f (try %u, %.2fs, %s)",
                        static_cast<unsigned>(impl_->rx_id),
                        static_cast<unsigned>(impl_->tx_id),
                        static_cast<unsigned>(impl_->block_size),
                        impl_->t3_gap,
                        static_cast<unsigned>(tries),
                        impl_->now() - t_start,
                        mode);
                    capture_line(msg2);

                    impl_->tx_seq = 0U;
                    impl_->rx_seq = 0U;
                    impl_->last_rx_frame.reset();
                    impl_->tp20_ready = true;
                    ++impl_->generation;
                    return ChannelInfo{impl_->tx_id, impl_->rx_id, impl_->generation};
                }

                if (impl_->aborted()) {
                    return Error::aborted("Aborted during TP2.0 channel setup");
                }

                // Missed this window: re-arm periodic 0xC0 if enabled.
                if (use_periodic && !periodic_mid.has_value() && impl_->port != nullptr) {
                    const auto rearm = impl_->port->start_periodic(kTpBroadcastId, req, kPeriodicC0Ms);
                    if (rearm.ok()) {
                        periodic_mid = rearm.value();
                    } else if (rearm.error().kind == ErrorKind::DeviceOpen) {
                        const std::string err_msg = "TP2.0 channel setup: " + rearm.error().message;
                        close();
                        return Error::device_open(err_msg);
                    }
                }
            }
        }

        if (impl_->aborted()) {
            stop_periodic_if_armed();
            return Error::aborted("Aborted during TP2.0 channel setup");
        }
        if (!periodic_mid.has_value()) {
            impl_->sleep(kTSetupRetry);
        }
    }

    stop_periodic_if_armed();
    if (impl_->aborted()) {
        return Error::aborted("Aborted during TP2.0 channel setup");
    }
    if (!saw_d0) {
        return Error::link("TP2.0 channel setup: no 0xD0 response (ECU asleep? wrong dest? wakeup/timing?)");
    }

    const std::string summary = impl_->failure_listen();
    if (impl_->aborted()) {
        return Error::aborted("Aborted during TP2.0 channel setup");
    }
    char hdr[96] = {};
    (void)std::snprintf(
        hdr, sizeof(hdr), "0xA1 FAIL after %u tries / %.1fs: ", static_cast<unsigned>(tries), impl_->now() - t_start);
    capture_line(std::string{hdr} + summary);
    return Error::link(summary);
}

Bytes OpenPortTp20::send(std::span<const std::uint8_t> kwp_msg) {
    if (!impl_->channel_up() || impl_->aborted()) {
        return {};
    }
    if (kwp_msg.size() > 0xFFFFU) {
        capture_line("TP2.0 TX: KWP payload exceeds 16-bit length prefix; dropped");
        return {};
    }

    Bytes payload;
    payload.reserve(2U + kwp_msg.size());
    proto::append_be16(payload, static_cast<std::uint16_t>(kwp_msg.size()));
    payload.insert(payload.end(), kwp_msg.begin(), kwp_msg.end());

    const std::size_t n = (payload.size() + 6U) / 7U;
    const std::size_t bs = std::clamp<std::size_t>(
        static_cast<std::size_t>(impl_->block_size), 1U, static_cast<std::size_t>(kMaxBlockSize));

    std::size_t i = 0U;
    while (i < n) {
        if (impl_->aborted()) {
            return {};
        }
        const std::size_t block_end = std::min(i + bs, n);
        const auto first_tx = impl_->transmit_block(payload, i, n, block_end);
        if (!first_tx.ok()) {
            if (first_tx.error().kind != ErrorKind::Aborted) {
                capture_line("TP2.0 TX: " + first_tx.error().message + "; channel treated as dropped");
            }
            return {};
        }

        const auto span_last = static_cast<std::uint8_t>((block_end - 1U - i) & 0x0FU);
        const auto last_seq = static_cast<std::uint8_t>((impl_->tx_seq + span_last) & 0x0FU);
        const auto want = static_cast<std::uint8_t>((last_seq + 1U) & 0x0FU);

        AckWait ack = impl_->wait_ack_outcome(want);
        int tries = 0;
        while (ack == AckWait::NoAck && tries < 2 && !impl_->aborted()) {
            ++tries;
            char msg[192] = {};
            (void)std::snprintf(
                msg,
                sizeof(msg),
                "TP2.0 TX: no ACK 0x%X for frames %zu..%zu of %zu; re-sending the block with the same sequence numbers (try %d)",
                static_cast<unsigned>(want),
                i,
                block_end,
                n,
                tries);
            capture_line(msg);

            const auto retry_tx = impl_->transmit_block(payload, i, n, block_end);
            if (!retry_tx.ok()) {
                if (retry_tx.error().kind != ErrorKind::Aborted) {
                    capture_line("TP2.0 TX: " + retry_tx.error().message + "; channel treated as dropped");
                }
                return {};
            }
            ack = impl_->wait_ack_outcome(want);
        }

        if (impl_->aborted()) {
            return {};
        }

        if (ack != AckWait::Acked) {
            char msg[160] = {};
            (void)std::snprintf(
                msg,
                sizeof(msg),
                "TP2.0 TX: block %zu..%zu of %zu not ACKed (%s); channel treated as dropped",
                i,
                block_end,
                n,
                ack_wait_name(ack));
            capture_line(msg);
            return {};
        }

        impl_->tx_seq = want; // Commit sequence only on confirmed ACK.
        i = block_end;
    }

    if (impl_->aborted()) {
        return {};
    }
    return impl_->recv_internal();
}

Bytes OpenPortTp20::recv() {
    return impl_->recv_internal();
}

void OpenPortTp20::keep_alive() {
    if (!impl_->channel_up()) {
        return;
    }
    if (impl_->port != nullptr) {
        const std::array<std::uint8_t, 1> ka = {kTpOpChanTest};
        const auto ignored = impl_->port->write_can(impl_->tx_id, ka, 100U);
        (void)ignored;
    }
}

void OpenPortTp20::set_fast_poll(bool on) {
    impl_->fast_poll = on;
}

void OpenPortTp20::set_abort_flag(const std::atomic<bool>* flag) noexcept {
    impl_->abort_flag = flag;
}

VoltageReading OpenPortTp20::read_voltage() {
    const auto opened = impl_->ensure_open();
    if (!opened.ok()) {
        return VoltageReading::unavailable(opened.error().message);
    }
    if (impl_->port == nullptr) {
        return VoltageReading::unavailable("J2534 device not open");
    }
    const auto res = impl_->port->read_vbatt();
    if (res.ok()) {
        return VoltageReading::from_millivolts(res.value());
    }
    capture_line("READ_VBATT failed on the open device: " + res.error().message);
    if (res.error().kind == ErrorKind::DeviceOpen) {
        // ERR_DEVICE_NOT_CONNECTED / ERR_INVALID_CHANNEL_ID: drop the dead handle so replug recovers.
        capture_line("READ_VBATT: the device is gone; closing the dead handle");
        close();
    }
    return VoltageReading::read_failed(res.error().message);
}

void OpenPortTp20::close() noexcept {
    if (impl_ != nullptr) {
        impl_->close_impl();
    }
}

namespace link_private {

std::unique_ptr<OpenPortTp20> OpenPortTestAccess::create_with_port(
    std::uint8_t dest,
    std::unique_ptr<J2534Port> port,
    Clock* clock) {
    auto transport = std::make_unique<OpenPortTp20>(std::string{}, dest);
    transport->impl_->port = std::move(port);
    if (clock != nullptr) {
        transport->impl_->clock = clock;
    }
    return transport;
}

void OpenPortTestAccess::inject_port(OpenPortTp20& transport, std::unique_ptr<J2534Port> port) {
    transport.impl_->port = std::move(port);
}

bool OpenPortTestAccess::has_port(const OpenPortTp20& transport) noexcept {
    return transport.impl_->port != nullptr;
}

void OpenPortTestAccess::set_locked_channel(
    OpenPortTp20& transport,
    std::uint32_t rx_id,
    std::uint32_t tx_id,
    std::uint8_t block_size) noexcept {
    transport.impl_->rx_id = rx_id;
    transport.impl_->tx_id = tx_id;
    transport.impl_->block_size = block_size;
    transport.impl_->tx_seq = 0U;
    transport.impl_->rx_seq = 0U;
    transport.impl_->last_rx_frame.reset();
    transport.impl_->tp20_ready = true;
}

void OpenPortTestAccess::set_ack_hard_cap(OpenPortTp20& transport, double secs) noexcept {
    transport.impl_->ack_hard_cap_s = secs;
}

void OpenPortTestAccess::set_t3_gap(OpenPortTp20& transport, double secs) noexcept {
    transport.impl_->t3_gap = secs;
}

void OpenPortTestAccess::apply_params(OpenPortTp20& transport, std::span<const std::uint8_t> params) {
    transport.impl_->apply_params(params);
}

std::uint8_t OpenPortTestAccess::block_size(const OpenPortTp20& transport) noexcept {
    return transport.impl_->block_size;
}

double OpenPortTestAccess::t3_gap(const OpenPortTp20& transport) noexcept {
    return transport.impl_->t3_gap;
}

bool OpenPortTestAccess::is_truncated_reply(std::span<const std::uint8_t> buf) noexcept {
    return is_truncated_reply_impl(buf);
}

} // namespace link_private

} // namespace med9
