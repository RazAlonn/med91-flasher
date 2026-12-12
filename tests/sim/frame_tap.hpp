#pragma once

#include "transport.hpp"

#include <cstdint>
#include <span>
#include <vector>

namespace med9::test {

// Transport decorator that records every KWP frame sent by the flasher while
// forwarding all 7 Transport methods unchanged to an inner Transport (e.g. FirmwareEcu).
class FrameTap final : public Transport {
public:
    explicit FrameTap(Transport& inner) noexcept : inner_(inner) {}

    Result<ChannelInfo> channel_setup() override { return inner_.channel_setup(); }

    Bytes send(std::span<const std::uint8_t> kwp_msg) override {
        sent.emplace_back(kwp_msg.begin(), kwp_msg.end());
        return inner_.send(kwp_msg);
    }

    Bytes recv() override { return inner_.recv(); }
    void keep_alive() override { inner_.keep_alive(); }
    void set_fast_poll(bool on) override { inner_.set_fast_poll(on); }
    VoltageReading read_voltage() override { return inner_.read_voltage(); }
    void reset_channel() noexcept override { inner_.reset_channel(); }
    [[nodiscard]] bool device_lost() const noexcept override { return inner_.device_lost(); }
    void close() noexcept override { inner_.close(); }

    std::vector<Bytes> sent;

private:
    Transport& inner_;
};

} // namespace med9::test
