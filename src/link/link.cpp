#include "link.hpp"
#include "capture.hpp"
#include "private/can_port.hpp"
#include "private/openport_test_hooks.hpp"
#include "private/tp20_channel.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace med9 {

namespace lp = med9::link_private;

struct Link::Impl {
    lp::LinkHost host;
    std::unique_ptr<lp::CanPort> port;
    std::string preferred_id;
    bool auto_selected = true;
    std::string active_id;
    std::string active_label;
    bool device_lost = false;
    SteadyClock default_clock;
    lp::Tp20Channel tp20;

    explicit Impl(std::uint8_t dest)
        : host(lp::make_openport_host()),
          tp20(dest, &default_clock) {}

    Done ensure_open() {
        if (port != nullptr) {
            // Session-pinning invariant: never re-probe or hop cables while a handle is open.
            return ok();
        }
        if (!host.open) {
            return Error::device_open("No OpenPort 2.0 host configured.");
        }

        if (!preferred_id.empty()) {
            lp::HostOpenResult opened = host.open(preferred_id);
            if (!opened.ok()) {
                return std::move(opened.error);
            }
            port = std::move(opened.port);
            active_id = preferred_id;
            active_label = !opened.label.empty() ? std::move(opened.label) : preferred_id;
            return ok();
        }

        if (host.probe) {
            const lp::HostProbe probed = host.probe();
            for (const auto& c : probed.choices) {
                if (!c.ready) {
                    continue;
                }
                lp::HostOpenResult opened = host.open(c.id);
                if (!opened.ok()) {
                    return std::move(opened.error);
                }
                port = std::move(opened.port);
                active_id = c.id;
                active_label = !opened.label.empty() ? std::move(opened.label) : c.label;
                return ok();
            }
            std::string msg;
            switch (probed.health) {
                case LinkHealth::DriverBlocked:
                    msg = "OpenPort 2.0 driver is blocked";
                    break;
                case LinkHealth::PermissionDenied:
                    msg = "Permission denied opening OpenPort 2.0";
                    break;
                case LinkHealth::Busy:
                    msg = "OpenPort 2.0 cable is in use by another application";
                    break;
                case LinkHealth::Searching:
                case LinkHealth::Connected:
                    msg = "No OpenPort 2.0 cable detected";
                    break;
            }
            if (!probed.guidance.empty()) {
                msg += ": " + probed.guidance;
            }
            return Error::device_open(std::move(msg));
        }

        lp::HostOpenResult opened = host.open({});
        if (!opened.ok()) {
            return std::move(opened.error);
        }
        port = std::move(opened.port);
        active_id.clear();
        active_label = std::move(opened.label);
        return ok();
    }

    void apply_unconnected_probe(LinkStatus& out, const lp::HostProbe& probed) const {
        out.choices = probed.choices;
        out.voltage = VoltageReading::unavailable();
        if (!preferred_id.empty()) {
            const CableChoice* target = nullptr;
            for (const auto& c : probed.choices) {
                if (c.id == preferred_id) {
                    target = &c;
                    break;
                }
            }
            if (target == nullptr) {
                out.health = LinkHealth::Searching;
                out.guidance = "Selected OpenPort 2.0 cable is not connected.";
                return;
            }
            if (!target->ready) {
                out.health = (target->issue == LinkHealth::DriverBlocked ||
                              target->issue == LinkHealth::PermissionDenied ||
                              target->issue == LinkHealth::Busy)
                                 ? target->issue
                                 : LinkHealth::Searching;
                out.guidance = target->guidance.empty() ? probed.guidance : target->guidance;
                return;
            }
            out.health = LinkHealth::Searching;
            out.guidance.clear();
            return;
        }
        out.health = (probed.health == LinkHealth::Connected) ? LinkHealth::Searching : probed.health;
        out.guidance = probed.guidance;
    }

    LinkStatus finish_poll_vbatt(LinkStatus out, bool reprobe_on_drop) {
        const auto vbatt = port->read_vbatt();
        if (vbatt.ok()) {
            out.health = LinkHealth::Connected;
            out.active_id = active_id;
            out.active_label = active_label;
            out.voltage = vbatt.value().has_value()
                              ? VoltageReading::from_millivolts(*vbatt.value())
                              : VoltageReading::unavailable();
            return out;
        }
        if (vbatt.error().kind == ErrorKind::DeviceOpen) {
            if (reprobe_on_drop) {
                capture_line("READ_VBATT: the device is gone; closing the dead handle");
            }
            close_impl();
            if (reprobe_on_drop) {
                const lp::HostProbe after_drop = host.probe ? host.probe() : lp::HostProbe{};
                apply_unconnected_probe(out, after_drop);
            } else {
                out.health = LinkHealth::Searching;
                out.voltage = VoltageReading::unavailable();
            }
            return out;
        }
        capture_line("READ_VBATT failed on the open device: " + vbatt.error().message);
        out.health = LinkHealth::Connected;
        out.active_id = active_id;
        out.active_label = active_label;
        out.voltage = VoltageReading::read_failed(vbatt.error().message);
        return out;
    }

    void reset_channel_impl() noexcept {
        tp20.send_disconnect(port.get());
        tp20.reset_channel();
        device_lost = false;
    }

    void close_impl() noexcept {
        tp20.send_disconnect(port.get());
        if (port != nullptr) {
            port->close();
            port.reset();
        }
        // Forget channel and active handle; fast_poll and preferred_id are preserved.
        active_id.clear();
        active_label.clear();
        device_lost = false;
        tp20.reset_channel();
    }
};

Link::Link(std::uint8_t dest)
    : impl_(std::make_unique<Impl>(dest)) {}

Link::~Link() {
    close();
}

void Link::select_cable(std::string_view id) {
    const std::string next_id(id);
    const bool switching_active =
        impl_->port != nullptr && !next_id.empty() && next_id != impl_->active_id;
    impl_->preferred_id = next_id;
    impl_->auto_selected = impl_->preferred_id.empty();
    if (switching_active) {
        impl_->close_impl();
    }
}

LinkStatus Link::poll() {
    LinkStatus out;
    out.auto_selected = impl_->auto_selected;
    out.preferred_id = impl_->preferred_id;
    impl_->device_lost = false;

    const lp::HostProbe probed = impl_->host.probe ? impl_->host.probe() : lp::HostProbe{};
    out.choices = probed.choices;

    if (impl_->port != nullptr) {
        const bool active_still_present =
            impl_->active_id.empty() || !impl_->host.probe ||
            std::any_of(probed.choices.begin(), probed.choices.end(), [&](const CableChoice& c) {
                return c.id == impl_->active_id && c.ready;
            });

        if (!active_still_present) {
            // Unplugged while idle: drop the dead handle in one tick with no "Read failed" flicker.
            impl_->close_impl();
        } else {
            return impl_->finish_poll_vbatt(std::move(out), true);
        }
    }

    const CableChoice* target = nullptr;
    if (!impl_->preferred_id.empty()) {
        for (const auto& c : probed.choices) {
            if (c.id == impl_->preferred_id) {
                target = &c;
                break;
            }
        }
        if (target == nullptr) {
            out.health = LinkHealth::Searching;
            out.guidance = "Selected OpenPort 2.0 cable is not connected.";
            out.voltage = VoltageReading::unavailable();
            return out;
        }
        if (!target->ready) {
            out.health = (target->issue == LinkHealth::DriverBlocked ||
                          target->issue == LinkHealth::PermissionDenied ||
                          target->issue == LinkHealth::Busy)
                             ? target->issue
                             : LinkHealth::Searching;
            out.guidance = target->guidance.empty() ? probed.guidance : target->guidance;
            out.voltage = VoltageReading::unavailable();
            return out;
        }
    } else {
        for (const auto& c : probed.choices) {
            if (c.ready) {
                target = &c;
                break;
            }
        }
        if (target == nullptr) {
            out.health = (probed.health == LinkHealth::Connected) ? LinkHealth::Searching : probed.health;
            out.guidance = probed.guidance;
            out.voltage = VoltageReading::unavailable();
            return out;
        }
    }

    if (!impl_->host.open) {
        out.health = LinkHealth::Searching;
        out.voltage = VoltageReading::unavailable();
        return out;
    }

    lp::HostOpenResult opened = impl_->host.open(target->id);
    if (!opened.ok()) {
        out.health = (opened.health == LinkHealth::Connected) ? LinkHealth::Searching : opened.health;
        out.guidance = opened.guidance.empty() ? opened.error.message : opened.guidance;
        out.voltage = VoltageReading::unavailable(opened.error.message);
        return out;
    }

    impl_->port = std::move(opened.port);
    impl_->active_id = target->id;
    impl_->active_label = !opened.label.empty() ? std::move(opened.label) : target->label;

    return impl_->finish_poll_vbatt(std::move(out), false);
}

Result<ChannelInfo> Link::channel_setup() {
    impl_->tp20.clear_ready();
    impl_->device_lost = false;
    if (impl_->tp20.aborted()) {
        return Error::aborted("Aborted during TP2.0 channel setup");
    }
    MED9_TRY_DONE(impl_->ensure_open());

    auto outcome = impl_->tp20.setup(impl_->port.get());
    if (outcome.close_device) {
        close();
    }
    return std::move(outcome.channel);
}

Bytes Link::send(std::span<const std::uint8_t> kwp_msg) {
    auto out = impl_->tp20.send(impl_->port.get(), kwp_msg);
    if (out.device_gone) {
        impl_->close_impl();
        impl_->device_lost = true;
    }
    return std::move(out.data);
}

Bytes Link::recv() {
    auto out = impl_->tp20.recv(impl_->port.get());
    if (out.device_gone) {
        impl_->close_impl();
        impl_->device_lost = true;
    }
    return std::move(out.data);
}

void Link::keep_alive() {
    if (impl_->tp20.keep_alive(impl_->port.get())) {
        impl_->close_impl();
        impl_->device_lost = true;
    }
}

void Link::set_fast_poll(bool on) {
    impl_->tp20.set_fast_poll(on);
}

void Link::set_abort_flag(const std::atomic<bool>* flag) noexcept {
    impl_->tp20.set_abort_flag(flag);
}

VoltageReading Link::read_voltage() {
    const auto opened = impl_->ensure_open();
    if (!opened.ok()) {
        return VoltageReading::unavailable(opened.error().message);
    }
    if (impl_->port == nullptr) {
        return VoltageReading::unavailable("OpenPort 2.0 device not open");
    }
    const auto res = impl_->port->read_vbatt();
    if (res.ok()) {
        if (!res.value().has_value()) {
            return VoltageReading::unavailable();
        }
        return VoltageReading::from_millivolts(*res.value());
    }
    capture_line("READ_VBATT failed on the open device: " + res.error().message);
    if (res.error().kind == ErrorKind::DeviceOpen) {
        capture_line("READ_VBATT: the device is gone; closing the dead handle");
        close();
    }
    return VoltageReading::read_failed(res.error().message);
}

void Link::reset_channel() noexcept {
    if (impl_ != nullptr) {
        impl_->reset_channel_impl();
    }
}

bool Link::device_lost() const noexcept {
    return impl_ != nullptr && impl_->device_lost;
}

void Link::close() noexcept {
    if (impl_ != nullptr) {
        impl_->close_impl();
    }
}

namespace link_private {

std::unique_ptr<Link> OpenPortTestAccess::create_with_port(
    std::uint8_t dest,
    std::unique_ptr<CanPort> port,
    Clock* clock) {
    auto transport = std::make_unique<Link>(dest);
    transport->impl_->host = LinkHost{};
    transport->impl_->port = std::move(port);
    if (clock != nullptr) {
        transport->impl_->tp20.set_clock(clock);
    }
    return transport;
}

std::unique_ptr<Link> OpenPortTestAccess::create_with_host(
    std::uint8_t dest,
    LinkHost host,
    Clock* clock) {
    auto transport = std::make_unique<Link>(dest);
    transport->impl_->host = std::move(host);
    if (clock != nullptr) {
        transport->impl_->tp20.set_clock(clock);
    }
    return transport;
}

void OpenPortTestAccess::inject_port(Link& transport, std::unique_ptr<CanPort> port) {
    transport.impl_->port = std::move(port);
}

bool OpenPortTestAccess::has_port(const Link& transport) noexcept {
    return transport.impl_->port != nullptr;
}

void OpenPortTestAccess::set_locked_channel(
    Link& transport,
    std::uint32_t rx_id,
    std::uint32_t tx_id,
    std::uint8_t block_size) noexcept {
    transport.impl_->tp20.set_locked_channel(rx_id, tx_id, block_size);
}

void OpenPortTestAccess::set_ack_hard_cap(Link& transport, double secs) noexcept {
    transport.impl_->tp20.set_ack_hard_cap(secs);
}

void OpenPortTestAccess::set_t3_gap(Link& transport, double secs) noexcept {
    transport.impl_->tp20.set_t3_gap(secs);
}

void OpenPortTestAccess::apply_params(Link& transport, std::span<const std::uint8_t> params) {
    transport.impl_->tp20.apply_params(params);
}

std::uint8_t OpenPortTestAccess::block_size(const Link& transport) noexcept {
    return transport.impl_->tp20.block_size();
}

double OpenPortTestAccess::t3_gap(const Link& transport) noexcept {
    return transport.impl_->tp20.t3_gap();
}

bool OpenPortTestAccess::is_truncated_reply(std::span<const std::uint8_t> buf) noexcept {
    return med9::link_private::is_truncated_reply(buf);
}

} // namespace link_private

} // namespace med9
