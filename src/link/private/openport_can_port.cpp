#include "private/can_port.hpp"
#include "private/openport_test_hooks.hpp"

#include "openport2/device.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace med9::link_private {
namespace {

constexpr std::uint32_t kCan500k = 500'000U;

[[nodiscard]] bool is_disconnect_err(openport2::Err err) noexcept {
    switch (err) {
        case openport2::Err::Disconnected:
        case openport2::Err::IoError:
        case openport2::Err::NotFound:
        case openport2::Err::DriverBlocked:
        case openport2::Err::PermissionDenied:
        case openport2::Err::Busy:
            return true;
        case openport2::Err::Ok:
        case openport2::Err::Timeout:
        case openport2::Err::ProtocolError:
        case openport2::Err::InvalidArgument:
            return false;
    }
    return false;
}

[[nodiscard]] Error map_status_error(const openport2::Status& st, std::string_view op_name) {
    std::string msg;
    if (!op_name.empty()) {
        msg.append(op_name);
        msg.append(": ");
    }
    msg.append(st.detail.empty() ? "OpenPort 2.0 operation failed" : st.detail);
    if (!st.guidance.empty() && msg.find(st.guidance) == std::string::npos) {
        msg.append(" (");
        msg.append(st.guidance);
        msg.push_back(')');
    }
    if (is_disconnect_err(st.err)) {
        return Error::device_open(std::move(msg));
    }
    return Error::link(std::move(msg));
}

[[nodiscard]] LinkHealth map_probe_summary(openport2::ProbeSummary summary) noexcept {
    switch (summary) {
        case openport2::ProbeSummary::Ready:
        case openport2::ProbeSummary::NotFound:
            return LinkHealth::Searching;
        case openport2::ProbeSummary::DriverBlocked:
            return LinkHealth::DriverBlocked;
        case openport2::ProbeSummary::PermissionDenied:
            return LinkHealth::PermissionDenied;
        case openport2::ProbeSummary::Busy:
            return LinkHealth::Busy;
    }
    return LinkHealth::Searching;
}

[[nodiscard]] LinkHealth map_endpoint_issue(openport2::EndpointHealth health) noexcept {
    switch (health) {
        case openport2::EndpointHealth::Ready:
            return LinkHealth::Searching;
        case openport2::EndpointHealth::DriverBlocked:
            return LinkHealth::DriverBlocked;
        case openport2::EndpointHealth::PermissionDenied:
            return LinkHealth::PermissionDenied;
        case openport2::EndpointHealth::Busy:
            return LinkHealth::Busy;
    }
    return LinkHealth::Searching;
}

[[nodiscard]] LinkHealth map_open_error_health(openport2::Err err) noexcept {
    switch (err) {
        case openport2::Err::DriverBlocked:
            return LinkHealth::DriverBlocked;
        case openport2::Err::PermissionDenied:
            return LinkHealth::PermissionDenied;
        case openport2::Err::Busy:
            return LinkHealth::Busy;
        case openport2::Err::Ok:
        case openport2::Err::NotFound:
        case openport2::Err::Timeout:
        case openport2::Err::Disconnected:
        case openport2::Err::ProtocolError:
        case openport2::Err::InvalidArgument:
        case openport2::Err::IoError:
            return LinkHealth::Searching;
    }
    return LinkHealth::Searching;
}

class OpenPortCanPort final : public CanPort {
public:
    explicit OpenPortCanPort(std::unique_ptr<openport2::Device> dev) noexcept
        : dev_(std::move(dev)) {}

    ~OpenPortCanPort() override { close(); }

    Done write_can(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t timeout_ms) override {
        if (dev_ == nullptr) {
            return Error::device_open("OpenPort 2.0 device is closed");
        }
        if (data.size() > 8U) {
            return Error::invalid_input("CAN payload cannot exceed 8 bytes");
        }

        // Pad short raw-CAN frames (e.g. 6-byte TP2.0 0xA0) to DLC=8 for MED9.1 compatibility.
        const openport2::Status st =
            dev_->write_can(can_id, data, timeout_ms, openport2::TxFlags::PadTo8);
        if (!st.ok()) {
            return map_status_error(st, "write_can");
        }

        if (echo_ring_.size() >= kEchoRingSize) {
            echo_ring_.pop_front();
        }
        echo_ring_.push_back(CanFrame{can_id, Bytes(data.begin(), data.end())});
        return ok();
    }

    Result<std::optional<CanFrame>> read_can(std::uint32_t timeout_ms) override {
        if (dev_ == nullptr) {
            return Error::device_open("OpenPort 2.0 device is closed");
        }

        constexpr std::size_t kMaxPostDeadlineDrain = 4096U;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        bool first = true;
        std::size_t post_deadline_drains = 0U;

        for (;;) {
            std::uint32_t wait_ms = 0U;
            if (first) {
                wait_ms = timeout_ms;
                first = false;
            } else {
                const auto now = std::chrono::steady_clock::now();
                if (timeout_ms > 0U && now < deadline) {
                    const auto rem =
                        std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
                    const auto clamped = std::clamp<std::int64_t>(
                        rem, 1, static_cast<std::int64_t>(timeout_ms));
                    wait_ms = static_cast<std::uint32_t>(clamped);
                } else {
                    if (post_deadline_drains >= kMaxPostDeadlineDrain) {
                        return std::optional<CanFrame>{std::nullopt};
                    }
                    ++post_deadline_drains;
                    // Drain already-queued frames behind an echo non-blockingly before giving up.
                    wait_ms = 0U;
                }
            }

            std::array<openport2::RxFrame, 1> batch{};
            std::size_t count = 0U;
            const openport2::Status st = dev_->read_can(batch, count, wait_ms);
            if (!st.ok()) {
                return map_status_error(st, "read_can");
            }
            if (count == 0U) {
                return std::optional<CanFrame>{std::nullopt};
            }

            const openport2::RxFrame& rx = batch[0];
            if (rx.is_tx_echo) {
                continue;
            }
            const auto payload = rx.payload();
            if (echo_ring_take(echo_ring_, rx.can_id, payload)) {
                continue;
            }
            return std::optional<CanFrame>{
                CanFrame{rx.can_id, Bytes(payload.begin(), payload.end())}};
        }
    }

    Result<std::optional<RawCanFrame>> read_raw(std::uint32_t timeout_ms) override {
        if (dev_ == nullptr) {
            return Error::device_open("OpenPort 2.0 device is closed");
        }
        std::array<openport2::RxFrame, 1> batch{};
        std::size_t count = 0U;
        const openport2::Status st = dev_->read_can(batch, count, timeout_ms);
        if (!st.ok()) {
            return map_status_error(st, "read_raw");
        }
        if (count == 0U) {
            return std::optional<RawCanFrame>{std::nullopt};
        }
        const openport2::RxFrame& rx = batch[0];
        const auto payload = rx.payload();
        return std::optional<RawCanFrame>{
            RawCanFrame{rx.can_id, Bytes(payload.begin(), payload.end()), rx.is_tx_echo}};
    }

    Result<std::optional<std::uint32_t>> read_vbatt() override {
        if (dev_ == nullptr) {
            return Error::device_open("OpenPort 2.0 device is closed");
        }
        std::uint32_t mv = 0U;
        const openport2::Status st = dev_->read_vbatt_mv(mv);
        if (!st.ok()) {
            return map_status_error(st, "READ_VBATT");
        }
        return std::optional<std::uint32_t>{mv};
    }

    Result<std::uint32_t> start_periodic(
        std::uint32_t can_id,
        std::span<const std::uint8_t> data,
        std::uint32_t interval_ms) override {
        if (dev_ == nullptr) {
            return Error::device_open("OpenPort 2.0 device is closed");
        }
        std::uint32_t msg_id = 0U;
        const openport2::Status st =
            dev_->start_periodic(can_id, data, interval_ms, openport2::TxFlags::PadTo8, msg_id);
        if (!st.ok()) {
            return map_status_error(st, "start_periodic");
        }
        return msg_id;
    }

    void stop_periodic(std::uint32_t msg_id) noexcept override {
        if (dev_ != nullptr) {
            dev_->stop_periodic(msg_id);
        }
    }

    void close() noexcept override {
        if (dev_ != nullptr) {
            dev_->close();
            dev_.reset();
        }
        echo_ring_.clear();
    }

private:
    std::unique_ptr<openport2::Device> dev_;
    std::deque<CanFrame> echo_ring_;
};

} // namespace

bool echo_ring_take(
    std::deque<CanFrame>& ring,
    std::uint32_t can_id,
    std::span<const std::uint8_t> data) {
    const auto it = std::find_if(ring.begin(), ring.end(), [&](const CanFrame& rec) {
        if (rec.can_id != can_id || data.size() < rec.data.size()) {
            return false;
        }
        // Only exact-length echoes or DLC-8 zero-padded echoes from TxFlags::PadTo8 match.
        if (data.size() != rec.data.size() && data.size() != 8U) {
            return false;
        }
        if (!std::equal(rec.data.begin(), rec.data.end(), data.begin())) {
            return false;
        }
        const auto tail = data.subspan(rec.data.size());
        return std::all_of(tail.begin(), tail.end(), [](std::uint8_t b) { return b == 0U; });
    });
    if (it == ring.end()) {
        return false;
    }
    ring.erase(it);
    return true;
}

std::unique_ptr<CanPort> OpenPortTestAccess::wrap_openport_device(
    std::unique_ptr<openport2::Device> dev) {
    return std::make_unique<OpenPortCanPort>(std::move(dev));
}

LinkHost make_openport_host() {
    LinkHost host;
    host.probe = []() -> HostProbe {
        const openport2::ProbeResult raw = openport2::probe();
        HostProbe out;
        out.health = map_probe_summary(raw.summary);
        out.guidance = raw.guidance;
        out.choices.reserve(raw.endpoints.size());
        for (const auto& ep : raw.endpoints) {
            CableChoice choice;
            choice.id = ep.id;
            choice.label = ep.label;
            choice.ready = (ep.health == openport2::EndpointHealth::Ready);
            choice.issue = map_endpoint_issue(ep.health);
            choice.guidance = ep.guidance;
            out.choices.push_back(std::move(choice));
        }
        return out;
    };

    host.open = [](std::string_view endpoint_id) -> HostOpenResult {
        HostOpenResult out;
        std::unique_ptr<openport2::Device> dev;
        const openport2::Status st = openport2::Device::open(dev, kCan500k, endpoint_id);
        if (!st.ok()) {
            out.health = map_open_error_health(st.err);
            out.guidance = st.guidance;
            out.error = map_status_error(st, "OpenPort 2.0 open");
            return out;
        }

        // Install a pass-all raw CAN filter (mask=0, pattern=0) and flush stale RX frames.
        std::uint32_t filter_id = 0U;
        const openport2::Status f_st = dev->add_pass_filter(0U, 0U, filter_id);
        if (!f_st.ok()) {
            dev->close();
            out.health = map_open_error_health(f_st.err);
            out.guidance = f_st.guidance;
            out.error = map_status_error(f_st, "OpenPort 2.0 filter setup");
            return out;
        }
        dev->clear_rx();

        out.label = std::string(dev->label());
        out.health = LinkHealth::Connected;
        out.port = std::make_unique<OpenPortCanPort>(std::move(dev));
        return out;
    };

    return host;
}

} // namespace med9::link_private
