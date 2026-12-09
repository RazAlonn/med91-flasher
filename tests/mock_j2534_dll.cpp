#include "link/private/j2534.hpp"

#include <cstdint>
#include <cstring>

namespace {

namespace lp = med9::link_private;

constexpr std::int32_t kErrInvalidFlags = 0x06;
constexpr std::int32_t kErrBufferEmpty = 0x10;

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

struct MockState {
    std::uint32_t dev_id = 0U;
    std::uint32_t chan_id = 0U;
    std::uint32_t vbatt_mv = 12450U;
    std::uint32_t next_periodic_id = 7U;
    char last_error[160] = {};
    MockStats stats{};
};

MockState g_state{};

void set_last_error(const char* msg) noexcept {
    std::memset(g_state.last_error, 0, sizeof(g_state.last_error));
    if (msg == nullptr) {
        return;
    }
    const std::size_t n = std::strlen(msg);
    const std::size_t copy_len = (n < sizeof(g_state.last_error) - 1U) ? n : (sizeof(g_state.last_error) - 1U);
    std::memcpy(g_state.last_error, msg, copy_len);
}

} // namespace

extern "C" {

void __stdcall MockJ2534Reset(std::uint32_t dev_id, std::uint32_t chan_id, std::uint32_t vbatt_mv) {
    g_state = MockState{};
    g_state.dev_id = dev_id;
    g_state.chan_id = chan_id;
    g_state.vbatt_mv = vbatt_mv;
}

void __stdcall MockJ2534GetStats(MockStats* out) {
    if (out != nullptr) {
        *out = g_state.stats;
    }
}

std::int32_t __stdcall PassThruOpen(const void* /*name*/, std::uint32_t* dev_id) {
    ++g_state.stats.open_calls;
    if (dev_id != nullptr) {
        *dev_id = g_state.dev_id;
    }
    return 0;
}

std::int32_t __stdcall PassThruClose(std::uint32_t dev_id) {
    ++g_state.stats.close_calls;
    g_state.stats.last_close_dev = dev_id;
    return 0;
}

std::int32_t __stdcall PassThruConnect(
    std::uint32_t dev_id,
    std::uint32_t protocol_id,
    std::uint32_t /*flags*/,
    std::uint32_t /*baudrate*/,
    std::uint32_t* chan_id) {
    ++g_state.stats.connect_calls;
    if (dev_id != g_state.dev_id || protocol_id != lp::kJ2534Can) {
        set_last_error("ERR_INVALID_DEVICE_ID");
        return 0x07;
    }
    if (chan_id != nullptr) {
        *chan_id = g_state.chan_id;
    }
    return 0;
}

std::int32_t __stdcall PassThruDisconnect(std::uint32_t chan_id) {
    ++g_state.stats.disconnect_calls;
    g_state.stats.last_disconnect_chan = chan_id;
    return 0;
}

std::int32_t __stdcall PassThruStartMsgFilter(
    std::uint32_t chan_id,
    std::uint32_t /*filter_type*/,
    const lp::PassThruMsg* mask,
    const lp::PassThruMsg* pattern,
    const lp::PassThruMsg* /*flow_control*/,
    std::uint32_t* filter_id) {
    ++g_state.stats.filter_calls;
    if (chan_id != g_state.chan_id) {
        set_last_error("ERR_INVALID_CHANNEL_ID");
        return lp::kErrInvalidChannelId;
    }
    if (mask == nullptr || pattern == nullptr) {
        set_last_error("ERR_NULL_PARAMETER");
        return 0x08;
    }
    g_state.stats.last_filter_mask_tx_flags = mask->tx_flags;
    g_state.stats.last_filter_pattern_tx_flags = pattern->tx_flags;
    if (mask->protocol_id != lp::kJ2534Can || pattern->protocol_id != lp::kJ2534Can ||
        mask->data_size != 4U || pattern->data_size != 4U) {
        set_last_error("ERR_INVALID_MSG");
        return 0x05;
    }
    if (mask->tx_flags != 0U || pattern->tx_flags != 0U) {
        set_last_error("ERR_INVALID_FLAGS");
        return kErrInvalidFlags;
    }
    if (filter_id != nullptr) {
        *filter_id = 1U;
    }
    return 0;
}

std::int32_t __stdcall PassThruWriteMsgs(
    std::uint32_t chan_id,
    const lp::PassThruMsg* msgs,
    std::uint32_t* num_msgs,
    std::uint32_t /*timeout*/) {
    ++g_state.stats.write_calls;
    if (chan_id != g_state.chan_id) {
        set_last_error("ERR_INVALID_CHANNEL_ID");
        return lp::kErrInvalidChannelId;
    }
    if (msgs != nullptr) {
        g_state.stats.last_write_tx_flags = msgs->tx_flags;
    }
    if (num_msgs != nullptr) {
        *num_msgs = 1U;
    }
    return 0;
}

std::int32_t __stdcall PassThruReadMsgs(
    std::uint32_t chan_id,
    lp::PassThruMsg* /*msgs*/,
    std::uint32_t* num_msgs,
    std::uint32_t /*timeout*/) {
    ++g_state.stats.read_calls;
    if (chan_id != g_state.chan_id) {
        set_last_error("ERR_INVALID_CHANNEL_ID");
        return lp::kErrInvalidChannelId;
    }
    if (num_msgs != nullptr) {
        *num_msgs = 0U;
    }
    return kErrBufferEmpty;
}

std::int32_t __stdcall PassThruGetLastError(char* error_desc) {
    if (error_desc != nullptr) {
        std::memcpy(error_desc, g_state.last_error, sizeof(g_state.last_error));
    }
    return 0;
}

std::int32_t __stdcall PassThruIoctl(
    std::uint32_t handle_id,
    std::uint32_t ioctl_id,
    const void* /*input*/,
    void* output) {
    if (ioctl_id == lp::kJ2534SetConfig) {
        ++g_state.stats.set_config_calls;
        return (handle_id == g_state.chan_id) ? 0 : lp::kErrInvalidChannelId;
    }
    if (ioctl_id == lp::kJ2534ClearRxBuffer) {
        ++g_state.stats.clear_rx_calls;
        return (handle_id == g_state.chan_id) ? 0 : lp::kErrInvalidChannelId;
    }
    if (ioctl_id == lp::kJ2534ReadVbatt) {
        ++g_state.stats.read_vbatt_calls;
        g_state.stats.last_vbatt_dev = handle_id;
        if (handle_id != g_state.dev_id) {
            set_last_error("ERR_INVALID_DEVICE_ID");
            return 0x07;
        }
        if (output != nullptr) {
            *static_cast<std::uint32_t*>(output) = g_state.vbatt_mv;
        }
        return 0;
    }
    return 0;
}

std::int32_t __stdcall PassThruStartPeriodicMsg(
    std::uint32_t chan_id,
    const lp::PassThruMsg* /*msg*/,
    std::uint32_t* msg_id,
    std::uint32_t /*interval_ms*/) {
    ++g_state.stats.start_periodic_calls;
    if (chan_id != g_state.chan_id) {
        set_last_error("ERR_INVALID_CHANNEL_ID");
        return lp::kErrInvalidChannelId;
    }
    if (msg_id != nullptr) {
        *msg_id = g_state.next_periodic_id++;
    }
    return 0;
}

std::int32_t __stdcall PassThruStopPeriodicMsg(std::uint32_t chan_id, std::uint32_t msg_id) {
    ++g_state.stats.stop_periodic_calls;
    g_state.stats.last_stop_periodic_chan = chan_id;
    g_state.stats.last_stop_periodic_id = msg_id;
    return (chan_id == g_state.chan_id) ? 0 : lp::kErrInvalidChannelId;
}

} // extern "C"
