#pragma once

#include "result.hpp"
#include "transport.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace med9::link_private {

// SAE J2534-1 v04.04 constants.
inline constexpr std::uint32_t kJ2534Can = 5U;        // ProtocolID = CAN (raw, never ISO15765)
inline constexpr std::uint32_t kJ2534PassFilter = 1U; // PASS_FILTER
inline constexpr std::uint32_t kJ2534Can500k = 500000U;

// PassThruIoctl SET_CONFIG: turn the cable's TX loopback off right after connect so OpenPort
// stops mirroring our own transmitted frames into the read buffer at the source.
inline constexpr std::uint32_t kJ2534SetConfig = 0x02U;
inline constexpr std::uint32_t kJ2534CfgLoopback = 0x03U;

// PassThruIoctl CLEAR_RX_BUFFER: flush stale frames after filter setup.
inline constexpr std::uint32_t kJ2534ClearRxBuffer = 0x08U;

// PassThruIoctl READ_VBATT (IoctlID 0x03 on the PassThruOpen device handle, NEVER the channel).
// Numerically equal to kJ2534CfgLoopback (0x03) but in a different namespace (IoctlID vs SET_CONFIG param).
inline constexpr std::uint32_t kJ2534ReadVbatt = 0x03U;

// TxFlags ISO15765_FRAME_PAD (0x40): set on every PassThruWriteMsgs so op20pt32.dll pads short
// raw-CAN frames (such as the 6-byte 0xA0 param request) to DLC=8 while DataSize keeps real length.
inline constexpr std::uint32_t kTxIso15765FramePad = 0x00000040U;

// J2534 RxStatus bit0 = TX_MSG_TYPE: loopback echo of our own transmit, never a real bus frame.
inline constexpr std::uint32_t kRxTxMsgType = 0x00000001U;

// Content-based echo backstop ring size (covers a burst; TP2.0 tester-TX and ECU-TX IDs always differ).
inline constexpr std::size_t kEchoRingSize = 16U;

// SAE J2534-1 v04.04 fatal return codes indicating a missing/disconnected handle.
// All other non-zero read codes (timeout 0x09, empty buffer 0x10, etc.) mean "no frame this time".
inline constexpr std::int32_t kErrInvalidChannelId = 0x02;
inline constexpr std::int32_t kErrDeviceNotConnected = 0x08;

// Exact SAE J2534-1 PASSTHRU_MSG binary layout (24-byte header + 4128-byte Data).
struct PassThruMsg {
    std::uint32_t protocol_id = kJ2534Can;
    std::uint32_t rx_status = 0U;
    std::uint32_t tx_flags = 0U;
    std::uint32_t timestamp = 0U;
    std::uint32_t data_size = 0U;
    std::uint32_t extra_data_index = 0U;
    std::array<std::uint8_t, 4128> data{};
};

static_assert(sizeof(PassThruMsg) == 24U + 4128U, "PASSTHRU_MSG layout must match J2534 ABI");

struct CanFrame {
    std::uint32_t can_id = 0U;
    Bytes data;

    [[nodiscard]] friend bool operator==(const CanFrame&, const CanFrame&) = default;
};

struct RawCanFrame {
    std::uint32_t can_id = 0U;
    Bytes data;
    bool is_tx_echo = false;

    [[nodiscard]] friend bool operator==(const RawCanFrame&, const RawCanFrame&) = default;
};

// Internal interface over J2534 runtime CAN calls so OpenPortTp20 can be unit-tested
// with a canned-frame mock without op20pt32.dll or hardware.
// Error convention: ErrorKind::DeviceOpen means the device or channel handle is gone
// (ERR_DEVICE_NOT_CONNECTED / ERR_INVALID_CHANNEL_ID); ErrorKind::Link is any other failure.
class J2534Port {
public:
    virtual ~J2534Port() = default;
    J2534Port(const J2534Port&) = delete;
    J2534Port& operator=(const J2534Port&) = delete;
    J2534Port(J2534Port&&) = delete;
    J2534Port& operator=(J2534Port&&) = delete;

    virtual Done write_can(std::uint32_t can_id, std::span<const std::uint8_t> data, std::uint32_t timeout_ms) = 0;

    // Ok(nullopt) = no frame this time; Error(DeviceOpen) = device/channel gone (stop at once).
    virtual Result<std::optional<CanFrame>> read_can(std::uint32_t timeout_ms) = 0;

    // Diagnostic raw read with no echo suppression and without touching the echo ring.
    virtual Result<std::optional<RawCanFrame>> read_raw(std::uint32_t timeout_ms) = 0;

    // J2534 READ_VBATT (IoctlID 0x03 on the device handle).
    virtual Result<std::uint32_t> read_vbatt() = 0;

    virtual void close() noexcept = 0;

    // Optional on-chip periodic CAN message (only used for 0xC0 broadcast setup).
    virtual Result<std::uint32_t> start_periodic(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t interval_ms) {
        (void)can_id;
        (void)data;
        (void)interval_ms;
        return Error::link("periodic messages not supported by this transport");
    }

    virtual void stop_periodic(std::uint32_t msg_id) noexcept {
        (void)msg_id;
    }

protected:
    J2534Port() = default;
};

// Load op20pt32.dll (or user-selected J2534 DLL), PassThruOpen, PassThruConnect(CAN 500k),
// install pass-all filter, set LOOPBACK=0, and CLEAR_RX_BUFFER.
// Returns ErrorKind::DeviceOpen on DLL load failure, missing required export, or PassThruOpen rc=8;
// returns ErrorKind::Link on any other open/connect failure.
[[nodiscard]] Result<std::unique_ptr<J2534Port>> open_j2534_port(std::string_view dll_path);

// Pure helpers (unit-tested offline without loading a DLL).
[[nodiscard]] bool read_rc_is_fatal(std::int32_t rc) noexcept;
[[nodiscard]] PassThruMsg build_tx_msg(std::uint32_t can_id, std::span<const std::uint8_t> data) noexcept;
[[nodiscard]] PassThruMsg build_filter_msg(std::uint32_t can_id) noexcept;
[[nodiscard]] std::optional<CanFrame> decode_read_msg(
    std::uint32_t rx_status,
    std::uint32_t data_size,
    std::span<const std::uint8_t> data);
[[nodiscard]] std::optional<RawCanFrame> decode_raw_msg(const PassThruMsg& msg);
[[nodiscard]] bool echo_ring_take(
    std::deque<CanFrame>& ring,
    std::uint32_t can_id,
    std::span<const std::uint8_t> data);

// Returns true when the given process environment variable is present and non-empty.
[[nodiscard]] bool env_var_is_set(const wchar_t* name) noexcept;

} // namespace med9::link_private
