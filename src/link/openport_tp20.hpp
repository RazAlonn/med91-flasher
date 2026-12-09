#pragma once

#include "transport.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace med9 {

namespace link_private {
struct OpenPortTestAccess;
} // namespace link_private

// Production Tactrix OpenPort 2.0 (J2534 raw CAN) VW TP2.0 + KWP2000 Transport.
class OpenPortTp20 final : public Transport {
public:
    static constexpr std::uint8_t kDefaultEcuDest = 0x01U;

    explicit OpenPortTp20(std::string dll_path, std::uint8_t dest = kDefaultEcuDest);
    ~OpenPortTp20() override;

    Result<ChannelInfo> channel_setup() override;
    Bytes send(std::span<const std::uint8_t> kwp_msg) override;
    Bytes recv() override;
    void keep_alive() override;
    void set_fast_poll(bool on) override;
    void set_abort_flag(const std::atomic<bool>* flag) noexcept override;
    VoltageReading read_voltage() override;
    void close() noexcept override;

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;

    friend struct link_private::OpenPortTestAccess;
};

} // namespace med9
