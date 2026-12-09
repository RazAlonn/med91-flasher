#include "link/private/j2534.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <span>
#include <string>
#include <vector>

namespace {

namespace lp = med9::link_private;

struct RawBuf {
    std::array<std::uint8_t, 4128> bytes{};
    std::uint32_t size = 0U;
};

RawBuf make_raw_can_buf(std::uint32_t can_id, std::span<const std::uint8_t> payload) {
    RawBuf out;
    out.bytes[0] = static_cast<std::uint8_t>((can_id >> 24U) & 0xFFU);
    out.bytes[1] = static_cast<std::uint8_t>((can_id >> 16U) & 0xFFU);
    out.bytes[2] = static_cast<std::uint8_t>((can_id >> 8U) & 0xFFU);
    out.bytes[3] = static_cast<std::uint8_t>(can_id & 0xFFU);
    for (std::size_t i = 0; i < payload.size(); ++i) {
        out.bytes.at(4U + i) = payload[i];
    }
    out.size = static_cast<std::uint32_t>(4U + payload.size());
    return out;
}

struct MockStats {
    std::uint32_t open_calls = 0U;
    std::uint32_t close_calls = 0U;
    std::uint32_t connect_calls = 0U;
    std::uint32_t disconnect_calls = 0U;
    std::uint32_t filter_calls = 0U;
    std::uint32_t set_config_calls = 0U;
    std::uint32_t clear_rx_calls = 0U;
    std::uint32_t read_vbatt_calls = 0U;
    std::uint32_t write_calls = 0U;
    std::uint32_t read_calls = 0U;
    std::uint32_t start_periodic_calls = 0U;
    std::uint32_t stop_periodic_calls = 0U;

    std::uint32_t last_close_dev = 0xFFFFFFFFU;
    std::uint32_t last_disconnect_chan = 0xFFFFFFFFU;
    std::uint32_t last_vbatt_dev = 0xFFFFFFFFU;
    std::uint32_t last_stop_periodic_chan = 0xFFFFFFFFU;
    std::uint32_t last_stop_periodic_id = 0xFFFFFFFFU;
    std::uint32_t last_filter_mask_tx_flags = 0xFFFFFFFFU;
    std::uint32_t last_filter_pattern_tx_flags = 0xFFFFFFFFU;
    std::uint32_t last_write_tx_flags = 0xFFFFFFFFU;
};

using FnMockReset = void(__stdcall*)(std::uint32_t, std::uint32_t, std::uint32_t);
using FnMockGetStats = void(__stdcall*)(MockStats*);

struct ModuleGuard {
    HMODULE mod = nullptr;
    explicit ModuleGuard(HMODULE m) noexcept : mod(m) {}
    ~ModuleGuard() {
        if (mod != nullptr) {
            (void)FreeLibrary(mod);
        }
    }
    ModuleGuard(const ModuleGuard&) = delete;
    ModuleGuard& operator=(const ModuleGuard&) = delete;
};

} // namespace

TEST_CASE("J2534 fatal read codes are strictly ERR_DEVICE_NOT_CONNECTED and ERR_INVALID_CHANNEL_ID") {
    CHECK(lp::read_rc_is_fatal(lp::kErrDeviceNotConnected));
    CHECK(lp::read_rc_is_fatal(lp::kErrInvalidChannelId));
    for (const std::int32_t rc : {0x00, 0x01, 0x07, 0x09, 0x10, 0x12}) {
        CHECK(!lp::read_rc_is_fatal(rc));
    }
}

TEST_CASE("J2534 READ_VBATT IoctlID is 0x03 and distinct from CLEAR_RX_BUFFER") {
    CHECK(lp::kJ2534ReadVbatt == 0x03U);
    CHECK(lp::kJ2534ReadVbatt != lp::kJ2534ClearRxBuffer);
}

TEST_CASE("J2534 decode_read_msg drops TX loopback echo, clamps wild size, drops runts, keeps ECU frames") {
    const std::array<std::uint8_t, 6> a0 = {0xA0U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU};
    const auto echo_buf = make_raw_can_buf(0x740U, a0);
    CHECK(!lp::decode_read_msg(lp::kRxTxMsgType, echo_buf.size, echo_buf.bytes).has_value());

    const std::array<std::uint8_t, 6> a1 = {0xA1U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU};
    const auto reply_buf = make_raw_can_buf(0x300U, a1);
    const auto decoded = lp::decode_read_msg(0U, reply_buf.size, reply_buf.bytes);
    REQUIRE(decoded.has_value());
    CHECK(decoded->can_id == 0x300U);
    CHECK(decoded->data == med9::Bytes(a1.begin(), a1.end()));

    // Wild driver-supplied data_size clamps safely to buffer size without OOB access.
    const auto wild = lp::decode_read_msg(0U, 99999U, reply_buf.bytes);
    REQUIRE(wild.has_value());
    CHECK(wild->can_id == 0x300U);
    CHECK(wild->data.size() == reply_buf.bytes.size() - 4U);

    // Runt frame (<4 bytes) is dropped.
    CHECK(!lp::decode_read_msg(0U, 3U, reply_buf.bytes).has_value());
}

TEST_CASE("J2534 build_tx_msg sets ISO15765_FRAME_PAD and preserves true DataSize") {
    const std::array<std::uint8_t, 6> a0 = {0xA0U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU};
    const auto msg = lp::build_tx_msg(0x740U, a0);
    CHECK(msg.protocol_id == lp::kJ2534Can);
    CHECK((msg.tx_flags & lp::kTxIso15765FramePad) == lp::kTxIso15765FramePad);
    CHECK(msg.data_size == 10U);
    CHECK(msg.data[0] == 0x00U);
    CHECK(msg.data[1] == 0x00U);
    CHECK(msg.data[2] == 0x07U);
    CHECK(msg.data[3] == 0x40U);
    CHECK(msg.data[4] == 0xA0U);
    CHECK(msg.data[9] == 0xFFU);
}

TEST_CASE("J2534 content echo backstop handles clear-bit loopback, DLC padding, and genuine ECU frames") {
    std::deque<lp::CanFrame> ring;
    const med9::Bytes sent = {0xA0U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU};

    // Exact match consumed once.
    ring.push_back(lp::CanFrame{0x740U, sent});
    CHECK(lp::echo_ring_take(ring, 0x740U, sent));
    CHECK(ring.empty());
    CHECK(!lp::echo_ring_take(ring, 0x740U, sent));

    // Real ECU 0xA1 on 0x300 passes through and leaves ring intact.
    ring.push_back(lp::CanFrame{0x740U, sent});
    const med9::Bytes ecu_a1 = {0xA1U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU};
    CHECK(!lp::echo_ring_take(ring, 0x300U, ecu_a1));
    CHECK(ring.size() == 1U);

    // Zero-padded DLC=8 echo of our 6-byte TX is dropped.
    const med9::Bytes padded_echo = {0xA0U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU, 0x00U, 0x00U};
    CHECK(lp::echo_ring_take(ring, 0x740U, padded_echo));
    CHECK(ring.empty());

    // Reversed-direction ECU 0xA0 on 0x300 or trailing non-zero byte on same ID passes through.
    ring.push_back(lp::CanFrame{0x740U, sent});
    CHECK(!lp::echo_ring_take(ring, 0x300U, sent));
    const med9::Bytes non_zero_tail = {0xA0U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU, 0x01U};
    CHECK(!lp::echo_ring_take(ring, 0x740U, non_zero_tail));
    CHECK(ring.size() == 1U);
}

TEST_CASE("J2534 build_filter_msg leaves TxFlags zero for CAN PASS_FILTER") {
    const auto msg = lp::build_filter_msg(0U);
    CHECK(msg.protocol_id == lp::kJ2534Can);
    CHECK(msg.tx_flags == 0U);
    CHECK(msg.data_size == 4U);
    CHECK(msg.data[0] == 0x00U);
    CHECK(msg.data[1] == 0x00U);
    CHECK(msg.data[2] == 0x00U);
    CHECK(msg.data[3] == 0x00U);
}

TEST_CASE("J2534 open_j2534_port returns DeviceOpen when DLL does not exist") {
    const auto res = lp::open_j2534_port(R"(C:\does\not\exist\op20pt32.dll)");
    REQUIRE(!res.ok());
    CHECK(res.error().kind == med9::ErrorKind::DeviceOpen);
}

TEST_CASE("J2534Device supports handle ID 0, zero filter TxFlags, and safe post-close calls") {
    const std::string dll_path{MED9_MOCK_J2534_DLL};
    const std::wstring wide_path(dll_path.begin(), dll_path.end());
    ModuleGuard pin{LoadLibraryW(wide_path.c_str())};
    REQUIRE(pin.mod != nullptr);

    const auto reset_fn = reinterpret_cast<FnMockReset>(GetProcAddress(pin.mod, "MockJ2534Reset"));
    const auto stats_fn = reinterpret_cast<FnMockGetStats>(GetProcAddress(pin.mod, "MockJ2534GetStats"));
    REQUIRE(reset_fn != nullptr);
    REQUIRE(stats_fn != nullptr);

    // Configure mock driver to return valid J2534 handle IDs 0 and 0.
    reset_fn(0U, 0U, 12450U);

    auto port_res = lp::open_j2534_port(dll_path);
    REQUIRE(port_res.ok());
    auto port = std::move(port_res).value();
    REQUIRE(port != nullptr);

    const auto vbatt = port->read_vbatt();
    REQUIRE(vbatt.ok());
    CHECK(vbatt.value() == 12450U);

    const std::array<std::uint8_t, 6> payload = {0xA0U, 0x0FU, 0xCAU, 0xFFU, 0x05U, 0xFFU};
    const auto wr = port->write_can(0x740U, payload, 100U);
    CHECK(wr.ok());

    const auto rd = port->read_can(1U);
    REQUIRE(rd.ok());
    CHECK(!rd.value().has_value());

    const auto per = port->start_periodic(0x200U, payload, 5U);
    REQUIRE(per.ok());
    port->stop_periodic(per.value());

    port->close();

    // Post-close operations must return DeviceOpen cleanly instead of dereferencing null pointers.
    const auto wr_after = port->write_can(0x740U, payload, 100U);
    REQUIRE(!wr_after.ok());
    CHECK(wr_after.error().kind == med9::ErrorKind::DeviceOpen);

    const auto rd_after = port->read_can(1U);
    REQUIRE(!rd_after.ok());
    CHECK(rd_after.error().kind == med9::ErrorKind::DeviceOpen);

    const auto raw_after = port->read_raw(1U);
    REQUIRE(!raw_after.ok());
    CHECK(raw_after.error().kind == med9::ErrorKind::DeviceOpen);

    const auto vbatt_after = port->read_vbatt();
    REQUIRE(!vbatt_after.ok());
    CHECK(vbatt_after.error().kind == med9::ErrorKind::DeviceOpen);

    const auto per_after = port->start_periodic(0x200U, payload, 5U);
    REQUIRE(!per_after.ok());
    CHECK(per_after.error().kind == med9::ErrorKind::DeviceOpen);

    port->stop_periodic(per.value());
    port->close();

    MockStats st{};
    stats_fn(&st);
    CHECK(st.open_calls == 1U);
    CHECK(st.connect_calls == 1U);
    CHECK(st.filter_calls == 1U);
    CHECK(st.last_filter_mask_tx_flags == 0U);
    CHECK(st.last_filter_pattern_tx_flags == 0U);
    CHECK(st.set_config_calls == 1U);
    CHECK(st.clear_rx_calls == 1U);
    CHECK(st.read_vbatt_calls == 1U);
    CHECK(st.last_vbatt_dev == 0U);
    CHECK(st.write_calls == 1U);
    CHECK(st.last_write_tx_flags == lp::kTxIso15765FramePad);
    CHECK(st.read_calls == 1U);
    CHECK(st.start_periodic_calls == 1U);
    CHECK(st.stop_periodic_calls == 1U);
    CHECK(st.last_stop_periodic_chan == 0U);
    CHECK(st.last_stop_periodic_id == per.value());
    CHECK(st.disconnect_calls == 1U);
    CHECK(st.last_disconnect_chan == 0U);
    CHECK(st.close_calls == 1U);
    CHECK(st.last_close_dev == 0U);
}

TEST_CASE("J2534Device loads and unloads cleanly via native backslash path") {
    std::string backslash_path{MED9_MOCK_J2534_DLL};
    std::replace(backslash_path.begin(), backslash_path.end(), '/', '\\');

    auto port_res = lp::open_j2534_port(backslash_path);
    REQUIRE(port_res.ok());
    auto port = std::move(port_res).value();
    REQUIRE(port != nullptr);
    port->close();
}
