#pragma once

#include "openport_tp20.hpp"
#include "private/j2534.hpp"
#include "transport.hpp"

#include <cstdint>
#include <memory>
#include <span>

namespace med9::link_private {

// Private test hooks for offline mock-CAN verification of OpenPortTp20 without op20pt32.dll.
struct OpenPortTestAccess {
    [[nodiscard]] static std::unique_ptr<OpenPortTp20> create_with_port(
        std::uint8_t dest,
        std::unique_ptr<J2534Port> port,
        Clock* clock = nullptr);

    static void inject_port(OpenPortTp20& transport, std::unique_ptr<J2534Port> port);
    [[nodiscard]] static bool has_port(const OpenPortTp20& transport) noexcept;

    static void set_locked_channel(
        OpenPortTp20& transport,
        std::uint32_t rx_id,
        std::uint32_t tx_id,
        std::uint8_t block_size = 0x0FU) noexcept;

    static void set_ack_hard_cap(OpenPortTp20& transport, double secs) noexcept;
    static void set_t3_gap(OpenPortTp20& transport, double secs) noexcept;
    static void apply_params(OpenPortTp20& transport, std::span<const std::uint8_t> params);

    [[nodiscard]] static std::uint8_t block_size(const OpenPortTp20& transport) noexcept;
    [[nodiscard]] static double t3_gap(const OpenPortTp20& transport) noexcept;
    [[nodiscard]] static bool is_truncated_reply(std::span<const std::uint8_t> buf) noexcept;
};

} // namespace med9::link_private
