#pragma once

#include "transport.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace med9 {

namespace link_private {
struct OpenPortTestAccess;
} // namespace link_private

enum class LinkHealth {
    Searching,
    Connected,
    DriverBlocked,
    PermissionDenied,
    Busy,
};

struct CableChoice {
    std::string id;
    std::string label;
    bool ready = true;
    LinkHealth issue = LinkHealth::Searching;
    std::string guidance;

    [[nodiscard]] friend bool operator==(const CableChoice&, const CableChoice&) = default;
};

struct LinkStatus {
    LinkHealth health = LinkHealth::Searching;
    std::string active_id;
    std::string active_label;
    std::string guidance;
    VoltageReading voltage;
    std::vector<CableChoice> choices;
    bool auto_selected = true;
    std::string preferred_id;

    [[nodiscard]] friend bool operator==(const LinkStatus&, const LinkStatus&) = default;
};

// Production Tactrix OpenPort 2.0 (native raw CAN) VW TP2.0 + KWP2000 Transport with hot-plug polling.
class Link final : public Transport {
public:
    static constexpr std::uint8_t kDefaultEcuDest = 0x01U;

    explicit Link(std::uint8_t dest = kDefaultEcuDest);
    ~Link() override;

    // Idle hot-plug & voltage poll. Never call during active ECU operations (e.g. Write).
    [[nodiscard]] LinkStatus poll();

    // Pin a specific cable endpoint ID, or pass empty string for automatic selection.
    void select_cable(std::string_view id);

    Result<ChannelInfo> channel_setup() override;
    Bytes send(std::span<const std::uint8_t> kwp_msg) override;
    Bytes recv() override;
    void keep_alive() override;
    void set_fast_poll(bool on) override;
    void set_abort_flag(const std::atomic<bool>* flag) noexcept override;
    VoltageReading read_voltage() override;
    void reset_channel() noexcept override;
    [[nodiscard]] bool device_lost() const noexcept override;
    void close() noexcept override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;

    friend struct link_private::OpenPortTestAccess;
};

} // namespace med9
