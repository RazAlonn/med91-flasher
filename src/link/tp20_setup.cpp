#include "private/tp20_channel.hpp"
#include "capture.hpp"
#include "private/can_port.hpp"
#include "private/os_env.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace med9::link_private {
namespace {

constexpr double kTSetupRetry = 0.005;
constexpr double kNegotiateTimeout = 0.1;
constexpr std::uint32_t kNegotiateReadMs = 50U;
constexpr std::uint32_t kPeriodicC0Ms = 5U; // J2534-1 spec floor; proven armed on-car.
constexpr double kBringupTotal = 12.0;
constexpr std::uint32_t kHostAttemptMs = 200U;

// ECU T3 clamp bounds (logged for evidence; TX pacing floor is 0.5 ms in tp20_data.cpp).
constexpr double kT3Floor = 0.0005;
constexpr double kT3Ceil = 0.020;

} // namespace

void Tp20Channel::apply_params(std::span<const std::uint8_t> d) {
    if (d.size() >= 2U && d[1] != 0U) {
        // Clamp to 15 so a single unacked block can never wrap the 4-bit TP2.0 sequence window.
        block_size_ = std::clamp<std::uint8_t>(d[1], 1U, kMaxBlockSize);
    } else {
        block_size_ = kMaxBlockSize;
    }
    if (d.size() >= 5U) {
        const double raw_t3 = decode_tp_time(d[4]);
        char buf[256] = {};
        (void)std::snprintf(
            buf,
            sizeof(buf),
            "0xA1 params raw=[%s] block_size=%u T3_byte=0x%02X decoded=%.4fs -> clamp[%.4f,%.4f]",
            format_hex(d).c_str(),
            static_cast<unsigned>(block_size_),
            static_cast<unsigned>(d[4]),
            raw_t3,
            kT3Floor,
            kT3Ceil);
        capture_line(buf);
        if (d[4] == 0xFFU) {
            t3_gap_ = kT3Default;
        } else {
            t3_gap_ = std::clamp(raw_t3, kT3Floor, kT3Ceil);
        }
    }
}

Result<Tp20Channel::NegotiateOutcome> Tp20Channel::negotiate_params(CanPort* port) {
    if (aborted()) {
        return Error::aborted("Aborted during TP2.0 parameter negotiation");
    }
    const double t0 = now();
    const double deadline = t0 + kNegotiateTimeout;
    const std::uint32_t primary = tx_id_;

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
        const auto got = read_frame(port, kNegotiateReadMs);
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
        // Normal direction: ECU answered our 0xA0 with 0xA1 on rx_id_.
        if (d.size() >= 6U && d[0] == kTpOpParamResp && frame.can_id == rx_id_) {
            apply_params(d);
            char msg[96] = {};
            (void)std::snprintf(msg, sizeof(msg), "0xA1 adopted (normal) %.2fs after 0xA0", now() - t0);
            capture_line(msg);
            return NegotiateOutcome::Locked;
        }
        // Reversed direction: ECU sent us a 0xA0 on rx_id_; adopt its params and answer 0xA1.
        if (d.size() >= 6U && d[0] == kTpOpParamReq && frame.can_id == rx_id_) {
            apply_params(d);
            std::array<std::uint8_t, 6> a1 = kTpParams;
            a1[0] = kTpOpParamResp;
            if (port != nullptr) {
                const auto wrote = port->write_can(tx_id_, a1, 100U);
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

Result<std::optional<Bytes>> Tp20Channel::read_setup_reply(
    CanPort* port,
    std::uint32_t resp_id,
    bool host_mode) const {
    const auto is_d0 = [resp_id](const CanFrame& frame) -> bool {
        return frame.can_id == resp_id && frame.data.size() >= 6U && frame.data.at(1U) == kTpOpSetupOk;
    };

    if (!host_mode) {
        if (aborted()) {
            return std::optional<Bytes>{std::nullopt};
        }
        MED9_TRY(got, read_frame(port, kHostAttemptMs));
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
        const auto clamped_ms =
            static_cast<std::uint32_t>(std::min(left_ms, static_cast<double>(kHostAttemptMs)));
        MED9_TRY(got, read_frame(port, clamped_ms));
        if (got.has_value() && is_d0(*got)) {
            return std::optional<Bytes>{std::move(got->data)};
        }
    }
    return std::optional<Bytes>{std::nullopt};
}

Tp20Channel::FailureListenResult Tp20Channel::failure_listen(CanPort* port) const {
    const std::uint32_t primary = tx_id_;
    const double listen_until = now() + 1.0;
    std::uint32_t raw_total = 0U;
    std::uint32_t echo_total = 0U;
    std::vector<CanFrame> real_seen;

    while (now() < listen_until && !aborted()) {
        if (port == nullptr) {
            break;
        }
        const std::uint32_t raw_timeout_ms = (abort_flag_ != nullptr) ? kAbortReadSliceMs : 50U;
        const auto got = port->read_raw(raw_timeout_ms);
        if (!got.ok()) {
            if (got.error().kind == ErrorKind::DeviceOpen) {
                return FailureListenResult{"TP2.0 channel setup: " + got.error().message, true};
            }
            break;
        }
        if (!got.value().has_value()) {
            continue;
        }
        const auto& frame = *got.value();
        ++raw_total;
        // OpenPort transmits 6-byte 0xA0 with TxFlags::PadTo8, so echoes may arrive as 6 or 8 bytes.
        const bool is_exact_a0_echo =
            frame.can_id == primary &&
            frame.data.size() == kTpParams.size() &&
            std::equal(kTpParams.begin(), kTpParams.end(), frame.data.begin());
        const bool is_padded_a0_echo =
            frame.can_id == primary &&
            frame.data.size() == 8U &&
            std::equal(kTpParams.begin(), kTpParams.end(), frame.data.begin()) &&
            frame.data[6] == 0x00U && frame.data[7] == 0x00U;
        if (frame.is_tx_echo || is_exact_a0_echo || is_padded_a0_echo) {
            ++echo_total;
            continue;
        }
        const bool already_seen = std::any_of(
            real_seen.begin(),
            real_seen.end(),
            [&](const CanFrame& prev) {
                return prev.can_id == frame.can_id && prev.data == frame.data;
            });
        if (!already_seen && real_seen.size() < 32U) {
            real_seen.push_back(CanFrame{frame.can_id, frame.data});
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

    const std::string d0_str = last_d0_.empty() ? "(none)" : format_hex(last_d0_);
    return FailureListenResult{
        "TP2.0 params: no 0xA1/0xA0 from ECU (sent 0xA0 to tx=" + format_hex_id(primary) +
            "). RAW 0xD0 = [" + d0_str + "]. After-0xD0 passive listen: [" + trace + "]",
        false};
}

SetupOutcome Tp20Channel::setup(CanPort* port) {
    tp20_ready_ = false;
    if (aborted()) {
        return SetupOutcome{Error::aborted("Aborted during TP2.0 channel setup"), false};
    }

    // Bounded stale-frame drain before 0xC0 (never inside the 0xD0 -> 0xA0 window).
    if (port != nullptr) {
        for (int i = 0; i < 64; ++i) {
            if (aborted()) {
                return SetupOutcome{Error::aborted("Aborted during TP2.0 channel setup"), false};
            }
            const auto drained = port->read_can(20U);
            if (!drained.ok()) {
                if (drained.error().kind == ErrorKind::DeviceOpen) {
                    const std::string err_msg = "TP2.0 channel setup: " + drained.error().message;
                    return SetupOutcome{Error::device_open(err_msg), true};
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
        dest_, kTpOpSetup, 0x00U, 0x10U, 0x00U, 0x03U, 0x01U
    };
    const std::uint32_t resp_id = kTpBroadcastId + static_cast<std::uint32_t>(dest_);

    const double t_start = now();
    const double overall = t_start + kBringupTotal;
    std::uint32_t tries = 0U;
    bool saw_d0 = false;

    bool use_periodic = !env_var_is_set("MED9_OPENPORT_NO_PERIODIC");
    if (!use_periodic) {
        capture_line("MED9_OPENPORT_NO_PERIODIC set -- periodic on-chip 0xC0 DISABLED (host re-fire loop)");
    }

    std::optional<std::uint32_t> periodic_mid;
    if (use_periodic && port != nullptr) {
        if (aborted()) {
            return SetupOutcome{Error::aborted("Aborted during TP2.0 channel setup"), false};
        }
        const auto per_res = port->start_periodic(kTpBroadcastId, req, kPeriodicC0Ms);
        if (per_res.ok()) {
            periodic_mid = per_res.value();
            capture_line(
                "periodic 0xC0 ARMED msgID=" + std::to_string(*periodic_mid) +
                " @" + std::to_string(kPeriodicC0Ms) + "ms -- cable re-fires (no host USB per fire)");
        } else if (per_res.error().kind == ErrorKind::DeviceOpen) {
            const std::string err_msg = "TP2.0 channel setup: " + per_res.error().message;
            return SetupOutcome{Error::device_open(err_msg), true};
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
            if (port != nullptr) {
                port->stop_periodic(mid);
            }
        }
    };

    while (now() < overall) {
        if (aborted()) {
            stop_periodic_if_armed();
            return SetupOutcome{Error::aborted("Aborted during TP2.0 channel setup"), false};
        }

        const bool host = !periodic_mid.has_value();
        if (host) {
            ++tries;
            if (port != nullptr) {
                const auto wrote = port->write_can(kTpBroadcastId, req, 100U);
                if (!wrote.ok()) {
                    const ErrorKind err_kind = wrote.error().kind;
                    const std::string err_msg = wrote.error().message;
                    if (err_kind == ErrorKind::DeviceOpen) {
                        return SetupOutcome{Error::device_open(err_msg), true};
                    }
                    return SetupOutcome{Error::link(err_msg), false};
                }
            }
        }

        const auto got = read_setup_reply(port, resp_id, host);
        if (!got.ok()) {
            stop_periodic_if_armed();
            const ErrorKind err_kind = got.error().kind;
            if (err_kind == ErrorKind::DeviceOpen) {
                capture_line("TP2.0 setup: " + got.error().message + "; closing the dead device");
                const std::string err_msg =
                    "TP2.0 channel setup: " + got.error().message + " (the device stopped answering)";
                return SetupOutcome{Error::device_open(err_msg), true};
            }
            capture_line("TP2.0 setup: " + got.error().message);
            const std::string err_msg = "TP2.0 channel setup: " + got.error().message;
            return SetupOutcome{Error::link(err_msg), false};
        }
        if (aborted()) {
            stop_periodic_if_armed();
            return SetupOutcome{Error::aborted("Aborted during TP2.0 channel setup"), false};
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
                rx_id_ = cand_rx;
                tx_id_ = cand_tx;
                last_d0_ = d;

                const char* mode = host ? "host" : "periodic";
                stop_periodic_if_armed();

                // Timing invariant: zero disk I/O between 0xD0 and 0xA0.
                const auto negotiated = negotiate_params(port);
                if (!negotiated.ok()) {
                    const Error err = negotiated.error();
                    if (err.kind == ErrorKind::Aborted) {
                        return SetupOutcome{err, false};
                    }
                    if (err.kind == ErrorKind::DeviceOpen) {
                        return SetupOutcome{Error::device_open("TP2.0 channel setup: " + err.message), true};
                    }
                    return SetupOutcome{Error::link("TP2.0 channel setup: " + err.message), false};
                }
                if (negotiated.value() == NegotiateOutcome::Locked) {
                    char msg1[160] = {};
                    (void)std::snprintf(
                        msg1,
                        sizeof(msg1),
                        "0xD0 OK dest=0x%02X resp_id=0x%03X -> rx_id=0x%03X tx_id=0x%03X",
                        static_cast<unsigned>(dest_),
                        static_cast<unsigned>(resp_id),
                        static_cast<unsigned>(rx_id_),
                        static_cast<unsigned>(tx_id_));
                    capture_line(msg1);

                    char msg2[192] = {};
                    (void)std::snprintf(
                        msg2,
                        sizeof(msg2),
                        "0xA1 OK locked rx_id=0x%03X tx_id=0x%03X block_size=%u t3_gap=%.4f (try %u, %.2fs, %s)",
                        static_cast<unsigned>(rx_id_),
                        static_cast<unsigned>(tx_id_),
                        static_cast<unsigned>(block_size_),
                        t3_gap_,
                        static_cast<unsigned>(tries),
                        now() - t_start,
                        mode);
                    capture_line(msg2);

                    tx_seq_ = 0U;
                    rx_seq_ = 0U;
                    last_rx_frame_.reset();
                    tp20_ready_ = true;
                    ++generation_;
                    return SetupOutcome{ChannelInfo{tx_id_, rx_id_, generation_}, false};
                }

                if (aborted()) {
                    return SetupOutcome{Error::aborted("Aborted during TP2.0 channel setup"), false};
                }

                // Missed this window: re-arm periodic 0xC0 if enabled.
                if (use_periodic && !periodic_mid.has_value() && port != nullptr) {
                    const auto rearm = port->start_periodic(kTpBroadcastId, req, kPeriodicC0Ms);
                    if (rearm.ok()) {
                        periodic_mid = rearm.value();
                    } else if (rearm.error().kind == ErrorKind::DeviceOpen) {
                        const std::string err_msg = "TP2.0 channel setup: " + rearm.error().message;
                        return SetupOutcome{Error::device_open(err_msg), true};
                    }
                }
            }
        }

        if (aborted()) {
            stop_periodic_if_armed();
            return SetupOutcome{Error::aborted("Aborted during TP2.0 channel setup"), false};
        }
        if (!periodic_mid.has_value()) {
            sleep(kTSetupRetry);
        }
    }

    stop_periodic_if_armed();
    if (aborted()) {
        return SetupOutcome{Error::aborted("Aborted during TP2.0 channel setup"), false};
    }
    if (!saw_d0) {
        return SetupOutcome{
            Error::link("TP2.0 channel setup: no 0xD0 response (ECU asleep? wrong dest? wakeup/timing?)"),
            false};
    }

    const FailureListenResult listen = failure_listen(port);
    if (aborted()) {
        return SetupOutcome{Error::aborted("Aborted during TP2.0 channel setup"), false};
    }
    if (listen.device_gone) {
        capture_line("TP2.0 setup: " + listen.summary + "; closing the dead device");
        return SetupOutcome{Error::device_open(listen.summary), true};
    }
    char hdr[96] = {};
    (void)std::snprintf(
        hdr, sizeof(hdr), "0xA1 FAIL after %u tries / %.1fs: ", static_cast<unsigned>(tries), now() - t_start);
    capture_line(std::string{hdr} + listen.summary);
    return SetupOutcome{Error::link(listen.summary), false};
}

} // namespace med9::link_private
