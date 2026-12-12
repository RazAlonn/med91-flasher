#pragma once

#include "private/can_port.hpp"
#include "result.hpp"
#include "transport.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>

namespace med9::link_private {

// VW TP2.0 wire constants shared across channel bring-up and data transfer.
inline constexpr std::uint32_t kTpBroadcastId = 0x200U;
inline constexpr std::uint32_t kMaxStdCanId = 0x7FFU;
inline constexpr std::uint8_t kMaxBlockSize = 0x0FU; // TP2.0 sequence numbers are 4-bit (0..15).
inline constexpr std::uint8_t kTpOpSetup = 0xC0U;
inline constexpr std::uint8_t kTpOpSetupOk = 0xD0U;
inline constexpr std::uint8_t kTpOpParamReq = 0xA0U;
inline constexpr std::uint8_t kTpOpParamResp = 0xA1U;
inline constexpr std::uint8_t kTpOpChanTest = 0xA3U;
inline constexpr std::uint8_t kTpOpBreak = 0xA4U;
inline constexpr std::uint8_t kTpOpDisconnect = 0xA8U;
inline constexpr std::uint8_t kTpDataBlockLast = 0x0U;
inline constexpr std::uint8_t kTpDataLastAck = 0x1U;
inline constexpr std::uint8_t kTpDataMore = 0x2U;
inline constexpr std::uint8_t kTpDataLastNoAck = 0x3U;
inline constexpr std::uint8_t kTpAckNotReady = 0x9U;
inline constexpr std::uint8_t kTpAckReady = 0xBU;

// Car-proven 0xA0 param request timing for 1K8907115F MED9.1:
// block_size=0x0F, T1=0xCA, T2=0xFF, T3=0x05 (0.5 ms), T4=0xFF.
inline constexpr std::array<std::uint8_t, 6> kTpParams = {
    kTpOpParamReq, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU
};

inline constexpr double kT3Default = 0.005;
inline constexpr double kAckHardCapS = 30.0;
inline constexpr std::uint32_t kAbortReadSliceMs = 20U;
inline constexpr double kAbortSleepSliceS = 0.020;

[[nodiscard]] double decode_tp_time(std::uint8_t b) noexcept;
[[nodiscard]] std::optional<std::size_t> padded_80ll_len(std::span<const std::uint8_t> buf) noexcept;
[[nodiscard]] bool is_truncated_reply(std::span<const std::uint8_t> buf) noexcept;
[[nodiscard]] std::string format_hex(std::span<const std::uint8_t> bytes);
[[nodiscard]] std::string format_hex_id(std::uint32_t can_id);

struct [[nodiscard]] SetupOutcome {
    Result<ChannelInfo> channel;
    bool close_device = false;
};

struct [[nodiscard]] DataOutcome {
    Bytes data;
    bool device_gone = false;
};

// VW TP2.0 channel state machine (bring-up, parameter negotiation, and block TX/RX).
class Tp20Channel {
public:
    Tp20Channel(std::uint8_t dest, Clock* clock) noexcept
        : dest_(dest), clock_(clock) {}

    [[nodiscard]] SetupOutcome setup(CanPort* port);
    [[nodiscard]] DataOutcome send(CanPort* port, std::span<const std::uint8_t> kwp_msg);
    [[nodiscard]] DataOutcome recv(CanPort* port);
    [[nodiscard]] bool keep_alive(CanPort* port);
    void send_disconnect(CanPort* port) const noexcept;

    void reset_channel() noexcept;
    void mark_channel_disconnected() noexcept;
    void clear_ready() noexcept { tp20_ready_ = false; }
    void apply_params(std::span<const std::uint8_t> d);

    void set_locked_channel(
        std::uint32_t rx_id,
        std::uint32_t tx_id,
        std::uint8_t block_size) noexcept;
    void set_ack_hard_cap(double secs) noexcept { ack_hard_cap_s_ = secs; }
    void set_t3_gap(double secs) noexcept { t3_gap_ = secs; }
    void set_fast_poll(bool on) noexcept { fast_poll_ = on; }
    void set_abort_flag(const std::atomic<bool>* flag) noexcept { abort_flag_ = flag; }
    void set_clock(Clock* clock) noexcept {
        if (clock != nullptr) {
            clock_ = clock;
        }
    }

    [[nodiscard]] bool aborted() const noexcept;
    [[nodiscard]] std::uint8_t block_size() const noexcept { return block_size_; }
    [[nodiscard]] double t3_gap() const noexcept { return t3_gap_; }

private:
    enum class CtrlFrame {
        NotControl,
        Handled,
        Disconnected,
    };

    enum class AckWait {
        Acked,
        NoAck,
        GiveUp,
        DeviceGone,
    };

    enum class NegotiateOutcome {
        Locked,
        TimedOut,
    };

    struct [[nodiscard]] FailureListenResult {
        std::string summary;
        bool device_gone = false;
    };

    [[nodiscard]] static const char* ack_wait_name(AckWait outcome) noexcept;

    [[nodiscard]] double now() const;
    void sleep(double secs) const;
    [[nodiscard]] bool channel_up(const CanPort* port) const noexcept;
    Result<std::optional<CanFrame>> read_frame(CanPort* port, std::uint32_t timeout_ms) const;

    Result<NegotiateOutcome> negotiate_params(CanPort* port);
    Result<std::optional<Bytes>> read_setup_reply(
        CanPort* port,
        std::uint32_t resp_id,
        bool host_mode) const;
    [[nodiscard]] FailureListenResult failure_listen(CanPort* port) const;

    void send_ack(CanPort* port, std::uint8_t next_seq);
    [[nodiscard]] bool resend_ack(CanPort* port) const;
    Done write_data_frame(
        CanPort* port,
        std::uint8_t op,
        std::uint8_t seq,
        std::span<const std::uint8_t> chunk) const;
    [[nodiscard]] std::pair<std::uint8_t, std::uint8_t> frame_op_seq(
        std::size_t j,
        std::size_t i,
        std::size_t n,
        std::size_t block_end) const noexcept;
    Done transmit_block(
        CanPort* port,
        std::span<const std::uint8_t> payload,
        std::size_t i,
        std::size_t n,
        std::size_t block_end) const;
    [[nodiscard]] CtrlFrame handle_control_frame(
        CanPort* port,
        std::span<const std::uint8_t> d) const;
    [[nodiscard]] AckWait wait_ack_outcome(CanPort* port, std::uint8_t expect_seq);
    [[nodiscard]] DataOutcome recv_internal(CanPort* port);

    std::uint8_t dest_ = 0x01U;
    std::uint32_t tx_id_ = 0U;
    std::uint32_t rx_id_ = 0x300U;
    std::uint8_t tx_seq_ = 0U;
    std::uint8_t rx_seq_ = 0U;
    std::uint8_t block_size_ = kMaxBlockSize;
    double t3_gap_ = kT3Default;
    std::uint32_t generation_ = 0U;
    Bytes last_d0_;
    std::optional<Bytes> last_rx_frame_;
    bool fast_poll_ = false;
    double ack_hard_cap_s_ = kAckHardCapS;
    bool tp20_ready_ = false;
    Clock* clock_ = nullptr;
    const std::atomic<bool>* abort_flag_ = nullptr;
};

} // namespace med9::link_private
