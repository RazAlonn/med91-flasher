#pragma once

#include "transport.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace med9::test {

// Real 52 ... freeze frame for P3019 from the reference capture (41 bytes).
inline constexpr std::array<std::uint8_t, 41> kFreezeFrameP3019 = {
    0x52U, 0x00U, 0x6CU, 0x01U, 0x64U, 0x02U, 0x02U, 0xFFU, 0x02U, 0x5CU, 0x71U, 0x00U, 0x00U, 0x00U,
    0x01U, 0x2EU, 0x5EU, 0x74U, 0x03U, 0xEFU, 0x02U, 0xC4U, 0x69U, 0x07U, 0x64U, 0x00U, 0x1AU, 0x28U,
    0x43U, 0x1AU, 0x28U, 0x46U, 0x12U, 0xFAU, 0x5DU, 0x15U, 0x7FU, 0x57U, 0x04U, 0x30U, 0x19U,
};

// MED9.1 ECU programming-engine simulator for offline testing.
// Test double only; never a substitute for real hardware verification.
class FirmwareEcu final : public Transport {
public:
    FirmwareEcu();
    FirmwareEcu(Bytes part_bytes, std::uint32_t seed_val, std::optional<Bytes> flash_image = std::nullopt);

    // Transport interface
    Result<ChannelInfo> channel_setup() override;
    Bytes send(std::span<const std::uint8_t> kwp_msg) override;
    Bytes recv() override;
    void keep_alive() override;
    void set_fast_poll(bool on) override;
    VoltageReading read_voltage() override;
    void close() noexcept override;

    // Drop the current channel (next request gets no answer until channel_setup).
    void kill_channel() noexcept { channel_dead_ = true; }

    // Model a power cycle: starts app only if degrade_flag is clear;
    // otherwise boots back into the programming engine ("cranks, no fire").
    void simulate_app_boot() noexcept;

    [[nodiscard]] bool in_programming_engine() const noexcept { return in_programming_engine_; }
    [[nodiscard]] bool degrade_flag() const noexcept { return degrade_flag_; }
    [[nodiscard]] std::uint8_t attempts() const noexcept { return attempts_; }
    [[nodiscard]] std::uint8_t finalized_count() const noexcept { return finalized_count_; }
    [[nodiscard]] std::uint8_t finalize_counter() const noexcept { return finalize_counter_; }

    // Observable ECU state & configuration
    Bytes part;
    std::uint32_t seed = 0x12345678U;
    Bytes flash;
    bool pending_on_long_ops = true;
    bool erase_resets = false;
    std::vector<bool> fast_poll_calls;
    std::uint32_t keep_alive_calls = 0U;

    std::uint32_t channel_generation = 0U;
    std::optional<std::size_t> download_start;
    Bytes written;
    std::vector<std::pair<std::size_t, std::size_t>> erased_regions;
    std::vector<std::string> event_log;

    // Test fault-injection hooks
    std::uint32_t drop_on_send = 0U; // 1-based send index to drop channel; 0 = never
    bool short_seed = false;
    std::atomic<bool>* abort_hook = nullptr;
    std::uint32_t abort_on_send = 0U;

    bool force_c5_fail = false;
    bool force_c5_silent = false;
    std::optional<std::uint32_t> c5_silent_after_results;
    std::optional<std::uint32_t> c5_fail_after_results;
    bool abort_on_c5_result = false;

    bool force_c4_poll_silent = false;
    std::deque<Bytes> erase_request_script;
    std::uint32_t scripted_erase_ran = 0U;
    std::uint32_t c4_result_polls = 0U;

    std::optional<std::uint32_t> voltage_mv;
    bool voltage_read_fails = false;
    bool reject_fast_timing = false;

    std::optional<std::uint8_t> c5_request_nrc;
    bool pending_on_10_85 = false;
    bool framed_pending_on_10_85 = false; // emits 80 03 7F 10 78 (car-observed KWP framing)
    bool abort_on_10_85 = false;
    std::uint32_t channel_setup_failures = 0U;
    bool channel_setup_device_open_fail = false;
    std::uint32_t abort_on_channel_setup = 0U;
    std::uint32_t channel_setup_calls = 0U;

    std::optional<Bytes> stale_measuring_reply;
    std::uint32_t dead_setups_after_erase = 0U;

    std::optional<std::pair<std::uint8_t, std::uint8_t>> nrc_for;
    bool abort_on_erase_request = false;
    bool abort_on_c5_request = false;
    std::vector<std::uint8_t> measuring_nrc_groups;
    std::optional<Bytes> c4_result_reply;

private:
    static Bytes nrc(std::uint8_t sid, std::uint8_t code);
    Bytes respond(std::span<const std::uint8_t> msg);

    bool sec_ = false;
    bool seed_requested_ = false;
    bool in_programming_engine_ = false;
    std::uint8_t xfer_fsm_ = 0U;
    bool degrade_flag_ = false;
    std::uint8_t attempts_ = 0U;
    std::uint8_t finalized_count_ = 0U;
    bool flag_set_this_session_ = false;
    std::uint8_t finalize_counter_ = 0U;
    std::optional<bool> check_result_;

    bool channel_open_ = false;
    bool channel_dead_ = false;
    bool erase_done_ = false;
    std::optional<std::size_t> download_end_;
    std::optional<Bytes> pending_;

    std::uint32_t send_count_ = 0U;
    std::uint32_t c5_results_served_ = 0U;
    std::uint32_t dead_setups_ = 0U;
};

// Minimal valid 2 MB MED9.1 image for offline protocol tests.
[[nodiscard]] Bytes make_valid_bin();

// Like make_valid_bin(), with a null-delimited VW part number stamped at 0x1C0080.
[[nodiscard]] Bytes make_valid_bin_with_pn(std::string_view part_number);

} // namespace med9::test
