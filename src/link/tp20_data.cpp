#include "private/tp20_channel.hpp"
#include "capture.hpp"
#include "private/can_port.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace med9::link_private {
namespace {

constexpr double kAckTimeout = 1.0;
constexpr std::uint32_t kRecvTimeoutMs = 1000U;
constexpr double kPollReadS = 0.9;
constexpr double kKeepaliveInterval = 0.4;
constexpr std::uint32_t kPollReadGranMs = 150U;
constexpr double kMinFrameSpacing = 0.0005;

} // namespace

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

double decode_tp_time(std::uint8_t b) noexcept {
    if (b == 0xFFU) {
        return 0.0;
    }
    constexpr std::array<double, 4> kScales = {0.1, 1.0, 10.0, 100.0};
    const std::size_t scale_idx = static_cast<std::size_t>((b >> 6U) & 0x03U);
    const double value = static_cast<double>(b & 0x3FU);
    return (kScales.at(scale_idx) * value) / 1000.0;
}

std::optional<std::size_t> padded_80ll_len(std::span<const std::uint8_t> buf) noexcept {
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

bool is_truncated_reply(std::span<const std::uint8_t> buf) noexcept {
    if (buf.size() < 2U) {
        return false;
    }
    if (padded_80ll_len(buf).has_value()) {
        return false; // Complete ISO-14230 `80 LL` frame (e.g. `80 03 7F 10 78`), not truncated.
    }
    const auto ln = static_cast<std::size_t>(
        (static_cast<std::uint16_t>(buf[0]) << 8U) | static_cast<std::uint16_t>(buf[1]));
    return 2U + ln > buf.size();
}

const char* Tp20Channel::ack_wait_name(AckWait outcome) noexcept {
    switch (outcome) {
        case AckWait::Acked:
            return "Acked";
        case AckWait::NoAck:
            return "NoAck";
        case AckWait::GiveUp:
            return "GiveUp";
        case AckWait::DeviceGone:
            return "DeviceGone";
    }
    return "Unknown";
}

bool Tp20Channel::aborted() const noexcept {
    return abort_flag_ != nullptr && abort_flag_->load(std::memory_order_acquire);
}

double Tp20Channel::now() const {
    return clock_->now_sec();
}

void Tp20Channel::sleep(double secs) const {
    if (secs <= 0.0 || aborted()) {
        return;
    }
    if (abort_flag_ == nullptr || secs <= kAbortSleepSliceS) {
        clock_->sleep_sec(secs);
        return;
    }
    const double end = now() + secs;
    while (!aborted()) {
        const double rem = end - now();
        if (rem <= 0.0) {
            break;
        }
        clock_->sleep_sec(std::min(rem, kAbortSleepSliceS));
    }
}

bool Tp20Channel::channel_up(const CanPort* port) const noexcept {
    return port != nullptr && tp20_ready_ && tx_id_ != 0U;
}

void Tp20Channel::mark_channel_disconnected() noexcept {
    tp20_ready_ = false;
    tx_id_ = 0U;
    rx_id_ = 0U;
    tx_seq_ = 0U;
    rx_seq_ = 0U;
    last_rx_frame_.reset();
}

void Tp20Channel::reset_channel() noexcept {
    tp20_ready_ = false;
    tx_id_ = 0U;
    rx_id_ = 0x300U;
    tx_seq_ = 0U;
    rx_seq_ = 0U;
    block_size_ = kMaxBlockSize;
    t3_gap_ = kT3Default;
    last_d0_.clear();
    last_rx_frame_.reset();
}

void Tp20Channel::set_locked_channel(
    std::uint32_t rx_id,
    std::uint32_t tx_id,
    std::uint8_t block_size) noexcept {
    rx_id_ = rx_id;
    tx_id_ = tx_id;
    block_size_ = block_size;
    tx_seq_ = 0U;
    rx_seq_ = 0U;
    last_rx_frame_.reset();
    tp20_ready_ = true;
}

Result<std::optional<CanFrame>> Tp20Channel::read_frame(CanPort* port, std::uint32_t timeout_ms) const {
    if (port == nullptr || aborted()) {
        return std::optional<CanFrame>{std::nullopt};
    }
    const std::uint32_t eff_ms =
        (abort_flag_ != nullptr) ? std::min(timeout_ms, kAbortReadSliceMs) : timeout_ms;
    return port->read_can(eff_ms);
}

void Tp20Channel::send_ack(CanPort* port, std::uint8_t next_seq) {
    rx_seq_ = static_cast<std::uint8_t>(next_seq & 0x0FU);
    if (port != nullptr) {
        const std::array<std::uint8_t, 1> ack = {
            static_cast<std::uint8_t>((kTpAckReady << 4U) | rx_seq_)
        };
        const auto ignored = port->write_can(tx_id_, ack, 100U);
        (void)ignored;
    }
}

bool Tp20Channel::resend_ack(CanPort* port) const {
    if (port != nullptr) {
        const std::array<std::uint8_t, 1> ack = {
            static_cast<std::uint8_t>((kTpAckReady << 4U) | rx_seq_)
        };
        const auto res = port->write_can(tx_id_, ack, 100U);
        return !res.ok() && res.error().kind == ErrorKind::DeviceOpen;
    }
    return false;
}

Done Tp20Channel::write_data_frame(
    CanPort* port,
    std::uint8_t op,
    std::uint8_t seq,
    std::span<const std::uint8_t> chunk) const {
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
        const auto res = port->write_can(tx_id_, std::span<const std::uint8_t>{frame.data(), 1U + n}, 100U);
        if (!res.ok()) {
            char hdr_hex[8] = {};
            (void)std::snprintf(hdr_hex, sizeof(hdr_hex), "%02X", static_cast<unsigned>(frame[0]));
            std::string msg =
                "write_can of data frame " + std::string{hdr_hex} + " failed: " + res.error().message;
            if (res.error().kind == ErrorKind::DeviceOpen) {
                return Error::device_open(std::move(msg));
            }
            return Error::link(std::move(msg));
        }
    }
    // Paced by the synchronous write round-trip itself; top up only if faster than 0.5 ms.
    const double spent = now() - t0;
    if (spent < kMinFrameSpacing && !aborted()) {
        sleep(kMinFrameSpacing - spent);
    }
    return ok();
}

std::pair<std::uint8_t, std::uint8_t> Tp20Channel::frame_op_seq(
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
    const auto seq = static_cast<std::uint8_t>((tx_seq_ + offset) & 0x0FU);
    return {op, seq};
}

Done Tp20Channel::transmit_block(
    CanPort* port,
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
        MED9_TRY_DONE(write_data_frame(port, op, seq, payload.subspan(byte_off, byte_len)));
    }
    return ok();
}

Tp20Channel::CtrlFrame Tp20Channel::handle_control_frame(
    CanPort* port,
    std::span<const std::uint8_t> d) const {
    if (d.empty() || ((d[0] >> 4U) != 0x0AU)) {
        return CtrlFrame::NotControl;
    }
    if (d[0] == kTpOpChanTest) {
        if (port != nullptr) {
            const std::array<std::uint8_t, 1> ka = {kTpOpChanTest};
            const auto ignored = port->write_can(tx_id_, ka, 100U);
            (void)ignored;
        }
        return CtrlFrame::Handled;
    }
    if (d[0] == kTpOpDisconnect || d[0] == kTpOpBreak) {
        return CtrlFrame::Disconnected;
    }
    return CtrlFrame::Handled;
}

Tp20Channel::AckWait Tp20Channel::wait_ack_outcome(CanPort* port, std::uint8_t expect_seq) {
    const auto want = static_cast<std::uint8_t>((kTpAckReady << 4U) | (expect_seq & 0x0FU));
    double deadline = now() + kAckTimeout;
    const double hard_cap = now() + ack_hard_cap_s_;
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
                ack_hard_cap_s_);
            capture_line(msg);
            return AckWait::GiveUp;
        }
        if (fast_poll_ && now() >= next_ka) {
            if (port != nullptr) {
                const std::array<std::uint8_t, 1> ka = {kTpOpChanTest};
                const auto ka_res = port->write_can(tx_id_, ka, 100U);
                if (!ka_res.ok() && ka_res.error().kind == ErrorKind::DeviceOpen) {
                    capture_line("TP2.0 TX: " + ka_res.error().message + " during keep-alive");
                    mark_channel_disconnected();
                    return AckWait::DeviceGone;
                }
            }
            next_ka = now() + kKeepaliveInterval;
        }
        const auto got = read_frame(port, 200U);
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
            mark_channel_disconnected();
            return (got.error().kind == ErrorKind::DeviceOpen) ? AckWait::DeviceGone : AckWait::GiveUp;
        }
        if (!got.value().has_value()) {
            continue;
        }
        const auto& frame = *got.value();
        if (frame.can_id != rx_id_ || frame.data.empty()) {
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
        switch (handle_control_frame(port, frame.data)) {
            case CtrlFrame::Disconnected:
                mark_channel_disconnected();
                return AckWait::GiveUp;
            case CtrlFrame::Handled:
            case CtrlFrame::NotControl:
                break;
        }
        if ((hdr >> 4U) <= kTpDataLastNoAck) {
            // If our previous RX ACK was lost on CAN, the ECU retransmits last_rx_frame_ before ACKing TX.
            if (last_rx_frame_.has_value() && *last_rx_frame_ == frame.data) {
                capture_line(
                    "TP2.0 TX: frame [" + format_hex(frame.data) +
                    "] re-sent by the ECU while waiting for ACK; ACKed again and dropped");
                if (resend_ack(port)) {
                    mark_channel_disconnected();
                    return AckWait::DeviceGone;
                }
                continue;
            }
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

DataOutcome Tp20Channel::recv_internal(CanPort* port) {
    if (!channel_up(port) || aborted()) {
        return {};
    }

    Bytes buf;
    const double first_wait = fast_poll_ ? kPollReadS : 5.0;
    double deadline = now() + first_wait;
    const double abs_deadline = now() + 30.0;
    std::uint8_t expect = rx_seq_;
    const std::uint32_t read_to = fast_poll_ ? kPollReadGranMs : kRecvTimeoutMs;
    double next_ka = now() + kKeepaliveInterval;

    while (now() < deadline && now() < abs_deadline) {
        if (aborted()) {
            return {};
        }
        if (fast_poll_ && now() >= next_ka) {
            if (port != nullptr) {
                const std::array<std::uint8_t, 1> ka = {kTpOpChanTest};
                const auto ka_res = port->write_can(tx_id_, ka, 100U);
                if (!ka_res.ok() && ka_res.error().kind == ErrorKind::DeviceOpen) {
                    capture_line("TP2.0 RX: " + ka_res.error().message + "; channel treated as dropped");
                    mark_channel_disconnected();
                    return DataOutcome{{}, true};
                }
            }
            next_ka = now() + kKeepaliveInterval;
        }

        const auto got = read_frame(port, read_to);
        if (aborted()) {
            return {};
        }
        if (!got.ok()) {
            capture_line("TP2.0 RX: " + got.error().message + "; channel treated as dropped");
            mark_channel_disconnected();
            return DataOutcome{{}, got.error().kind == ErrorKind::DeviceOpen};
        }
        if (!got.value().has_value()) {
            continue;
        }

        const auto& frame = *got.value();
        if (frame.can_id != rx_id_ || frame.data.empty()) {
            continue;
        }

        switch (handle_control_frame(port, frame.data)) {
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
            if (last_rx_frame_.has_value() && *last_rx_frame_ == frame.data) {
                capture_line(
                    "TP2.0 RX: frame [" + format_hex(frame.data) +
                    "] re-sent by the ECU; ACKed again and dropped");
                if (resend_ack(port)) {
                    mark_channel_disconnected();
                    return DataOutcome{{}, true};
                }
            }
            continue;
        }

        buf.insert(buf.end(), frame.data.begin() + 1, frame.data.end());
        expect = static_cast<std::uint8_t>((seq + 1U) & 0x0FU);
        deadline = std::min(now() + 5.0, abs_deadline);
        next_ka = now() + kKeepaliveInterval;

        // Commit rx_seq_ and last_rx_frame_ only at ACK boundaries (or completed NoAck messages)
        // so a timed-out partial kTpDataMore sequence does not poison deduplication or rx_seq_.
        if (op == kTpDataBlockLast || op == kTpDataLastAck) {
            last_rx_frame_ = frame.data;
            send_ack(port, expect);
        } else if (op == kTpDataLastNoAck) {
            rx_seq_ = expect;
            last_rx_frame_.reset();
        }
        if (op == kTpDataLastAck || op == kTpDataLastNoAck) {
            if (buf.size() >= 2U) {
                const auto padded_len = padded_80ll_len(buf);
                const std::size_t ln = padded_len.has_value()
                    ? *padded_len
                    : static_cast<std::size_t>(
                          (static_cast<std::uint16_t>(buf.at(0U)) << 8U) |
                          static_cast<std::uint16_t>(buf.at(1U)));
                if (is_truncated_reply(buf)) {
                    capture_line(
                        "  WARNING recv: declared KWP len " + std::to_string(ln) + " > " +
                        std::to_string(buf.size() - 2U) + " reassembled bytes (truncated reply)");
                }
                const std::size_t end = std::min<std::size_t>(2U + ln, buf.size());
                return DataOutcome{
                    Bytes(buf.begin() + 2, buf.begin() + static_cast<std::ptrdiff_t>(end)), false};
            }
            return DataOutcome{std::move(buf), false};
        }
    }
    return {};
}

DataOutcome Tp20Channel::send(CanPort* port, std::span<const std::uint8_t> kwp_msg) {
    if (!channel_up(port) || aborted()) {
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
        static_cast<std::size_t>(block_size_), 1U, static_cast<std::size_t>(kMaxBlockSize));

    std::size_t i = 0U;
    while (i < n) {
        if (aborted()) {
            return {};
        }
        const std::size_t block_end = std::min(i + bs, n);
        const auto first_tx = transmit_block(port, payload, i, n, block_end);
        if (!first_tx.ok()) {
            if (first_tx.error().kind != ErrorKind::Aborted) {
                capture_line("TP2.0 TX: " + first_tx.error().message + "; channel treated as dropped");
                mark_channel_disconnected();
                return DataOutcome{{}, first_tx.error().kind == ErrorKind::DeviceOpen};
            }
            return {};
        }

        const auto span_last = static_cast<std::uint8_t>((block_end - 1U - i) & 0x0FU);
        const auto last_seq = static_cast<std::uint8_t>((tx_seq_ + span_last) & 0x0FU);
        const auto want = static_cast<std::uint8_t>((last_seq + 1U) & 0x0FU);

        AckWait ack = wait_ack_outcome(port, want);
        int tries = 0;
        while (ack == AckWait::NoAck && tries < 2 && !aborted()) {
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

            const auto retry_tx = transmit_block(port, payload, i, n, block_end);
            if (!retry_tx.ok()) {
                if (retry_tx.error().kind != ErrorKind::Aborted) {
                    capture_line("TP2.0 TX: " + retry_tx.error().message + "; channel treated as dropped");
                    mark_channel_disconnected();
                    return DataOutcome{{}, retry_tx.error().kind == ErrorKind::DeviceOpen};
                }
                return {};
            }
            ack = wait_ack_outcome(port, want);
        }

        if (aborted()) {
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
            mark_channel_disconnected();
            return DataOutcome{{}, ack == AckWait::DeviceGone};
        }

        tx_seq_ = want; // Commit sequence only on confirmed ACK.
        i = block_end;
    }

    if (aborted()) {
        return {};
    }
    return recv_internal(port);
}

DataOutcome Tp20Channel::recv(CanPort* port) {
    return recv_internal(port);
}

bool Tp20Channel::keep_alive(CanPort* port) {
    if (!channel_up(port)) {
        return false;
    }
    if (port != nullptr) {
        const std::array<std::uint8_t, 1> ka = {kTpOpChanTest};
        const auto res = port->write_can(tx_id_, ka, 100U);
        if (!res.ok() && res.error().kind == ErrorKind::DeviceOpen) {
            capture_line("TP2.0 keep-alive: " + res.error().message + "; closing dead device");
            mark_channel_disconnected();
            return true;
        }
    }
    return false;
}

void Tp20Channel::send_disconnect(CanPort* port) const noexcept {
    if (port == nullptr || tx_id_ == 0U) {
        return;
    }
    try {
        const std::array<std::uint8_t, 1> disc = {kTpOpDisconnect};
        const auto ignored = port->write_can(tx_id_, disc, 100U);
        (void)ignored;
    } catch (...) {
    }
}

} // namespace med9::link_private
