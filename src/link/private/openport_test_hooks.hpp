#pragma once

#include "link.hpp"
#include "private/can_port.hpp"
#include "transport.hpp"

#include <cstdint>
#include <memory>
#include <span>

namespace openport2 {
class Device;
} // namespace openport2

namespace med9::link_private {

// Private test hooks for offline mock-CAN and hot-plug verification of Link without real hardware.
struct OpenPortTestAccess {
    [[nodiscard]] static std::unique_ptr<Link> create_with_port(
        std::uint8_t dest,
        std::unique_ptr<CanPort> port,
        Clock* clock = nullptr);

    [[nodiscard]] static std::unique_ptr<Link> create_with_host(
        std::uint8_t dest,
        LinkHost host,
        Clock* clock = nullptr);

    static void inject_port(Link& transport, std::unique_ptr<CanPort> port);
    [[nodiscard]] static bool has_port(const Link& transport) noexcept;

    static void set_locked_channel(
        Link& transport,
        std::uint32_t rx_id,
        std::uint32_t tx_id,
        std::uint8_t block_size = 0x0FU) noexcept;

    static void set_ack_hard_cap(Link& transport, double secs) noexcept;
    static void set_t3_gap(Link& transport, double secs) noexcept;
    static void apply_params(Link& transport, std::span<const std::uint8_t> params);

    [[nodiscard]] static std::uint8_t block_size(const Link& transport) noexcept;
    [[nodiscard]] static double t3_gap(const Link& transport) noexcept;
    [[nodiscard]] static bool is_truncated_reply(std::span<const std::uint8_t> buf) noexcept;
    [[nodiscard]] static std::unique_ptr<CanPort> wrap_openport_device(
        std::unique_ptr<openport2::Device> dev);
};

} // namespace med9::link_private
