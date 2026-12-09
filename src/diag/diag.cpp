#include "diag.hpp"

#include "protocol.hpp"

#include <array>
#include <cstdio>
#include <string_view>
#include <utility>

namespace med9::diag {

namespace {

constexpr std::array<std::string_view, 4> kRequiredCatalogFiles = {
    "ecu_map.json",
    "measuring_axx.json",
    "measuring_cdl.json",
    "fault_codes.json",
};

constexpr double kPendingPollStepSec = 0.01;

class FastPollScope {
public:
    explicit FastPollScope(Transport& tx) : tx_(tx) {
        tx_.set_fast_poll(true);
    }
    ~FastPollScope() {
        tx_.set_fast_poll(false);
    }

    FastPollScope(const FastPollScope&) = delete;
    FastPollScope& operator=(const FastPollScope&) = delete;
    FastPollScope(FastPollScope&&) = delete;
    FastPollScope& operator=(FastPollScope&&) = delete;

private:
    Transport& tx_;
};

[[nodiscard]] std::string hex_byte(std::uint8_t v) {
    std::array<char, 8> buf{};
    const int n = std::snprintf(buf.data(), buf.size(), "0x%02X", static_cast<unsigned>(v));
    return (n > 0) ? std::string(buf.data(), static_cast<std::size_t>(n)) : std::string{};
}

[[nodiscard]] std::string hex_bytes(std::span<const std::uint8_t> data) {
    std::string out;
    out.reserve(data.size() * 3U);
    std::array<char, 4> buf{};
    for (std::size_t i = 0U; i < data.size(); ++i) {
        if (i > 0U) {
            out.push_back(' ');
        }
        const auto byte_res = proto::read_u8(data, i);
        const unsigned val = byte_res.ok() ? static_cast<unsigned>(byte_res.value()) : 0U;
        const int n = std::snprintf(buf.data(), buf.size(), "%02x", val);
        if (n > 0) {
            out.append(buf.data(), static_cast<std::size_t>(n));
        }
    }
    return out;
}

[[nodiscard]] bool is_response_pending(std::span<const std::uint8_t> frame) noexcept {
    if (frame.size() < 3U) {
        return false;
    }
    const auto b0 = proto::read_u8(frame, 0U);
    const auto b2 = proto::read_u8(frame, 2U);
    return b0.ok() && b2.ok() && b0.value() == 0x7FU && b2.value() == 0x78U;
}

} // namespace

Result<std::size_t> verify_catalog_dir(const std::filesystem::path& data_dir) {
    for (const std::string_view name : kRequiredCatalogFiles) {
        const auto full = data_dir / name;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(full, ec) || ec) {
            return Error::io("Missing diagnostic catalog file: " + std::string{name});
        }
    }
    return kRequiredCatalogFiles.size();
}

DiagSession::DiagSession(Transport& transport, Clock& clock, DiagCallbacks callbacks)
    : tx_(transport),
      clock_(clock),
      callbacks_(std::move(callbacks)) {}

bool DiagSession::aborted() const noexcept {
    return callbacks_.abort_flag != nullptr &&
           callbacks_.abort_flag->load(std::memory_order_acquire);
}

void DiagSession::say(std::string_view msg) {
    if (callbacks_.log) {
        callbacks_.log(msg);
    }
}

void DiagSession::notify_channel_generation(std::uint32_t generation) noexcept {
    if (generation != channel_generation_) {
        fast_timing_generation_.reset();
    }
    channel_generation_ = generation;
}

Done DiagSession::disable_fast_timing() {
    const bool was_active_on_channel =
        fast_timing_generation_.has_value() &&
        channel_generation_ > 0U &&
        *fast_timing_generation_ == channel_generation_;
    fast_timing_enabled_ = false;
    fast_timing_generation_.reset();
    fast_timing_attempted_generation_.reset();
    if (was_active_on_channel) {
        // Rebuilding the TP2.0 channel resets the ECU back to default timing parameters.
        return reconnect("default timing");
    }
    return ok();
}

Done DiagSession::reconnect(std::string_view label) {
    fast_timing_generation_.reset();
    Error last_err = Error::link("TP2.0 channel setup failed");
    for (std::uint32_t attempt = 1U; attempt <= kDiagReconnectTries; ++attempt) {
        if (aborted()) {
            return Error::aborted("Aborted during diagnostic reconnect");
        }
        auto setup = tx_.channel_setup();
        if (setup.ok()) {
            channel_generation_ = setup.value().generation;
            return ok();
        }
        last_err = std::move(setup).error();
        if (last_err.kind == ErrorKind::DeviceOpen || last_err.kind == ErrorKind::Aborted) {
            return last_err;
        }
        say("  " + std::string{label} + ": channel setup attempt " +
            std::to_string(attempt) + "/" + std::to_string(kDiagReconnectTries) +
            " failed (" + last_err.message + ")");
        if (attempt < kDiagReconnectTries) {
            if (aborted()) {
                return Error::aborted("Aborted during diagnostic reconnect");
            }
            clock_.sleep_sec(kDiagReconnectGapSec);
        }
    }
    return last_err;
}

Result<Bytes> DiagSession::wait_while_pending(
    Bytes rx,
    std::string_view what,
    double t0,
    double pending_deadline_sec) {
    while (is_response_pending(rx)) {
        if (aborted()) {
            return Error::aborted(std::string{what} + ": aborted while ECU pending");
        }
        if ((clock_.now_sec() - t0) >= pending_deadline_sec) {
            return Error::timeout(std::string{what} + ": ECU stayed busy (0x78) past deadline");
        }
        Bytes next = proto::strip_kwp_header(tx_.recv());
        if (aborted()) {
            return Error::aborted(std::string{what} + ": aborted while ECU pending");
        }
        if (next.empty()) {
            clock_.sleep_sec(kPendingPollStepSec);
            if ((clock_.now_sec() - t0) >= pending_deadline_sec) {
                return Error::timeout(std::string{what} + ": no reply after 0x78 pending");
            }
            continue;
        }
        rx = std::move(next);
        if (is_response_pending(rx)) {
            // Pace consecutive 0x78 frames so virtual clocks advance and real CPUs do not busy-spin.
            clock_.sleep_sec(kPendingPollStepSec);
        }
    }
    return rx;
}

DiagSession::DetailedExchange DiagSession::exchange_detailed(
    std::span<const std::uint8_t> msg,
    std::optional<std::uint8_t> expect_sid,
    std::string_view what,
    double pending_deadline_sec) {
    if (aborted()) {
        return {Error::aborted(std::string{what} + ": aborted"), false, std::nullopt};
    }

    const double t0 = clock_.now_sec();
    Bytes initial = proto::strip_kwp_header(tx_.send(msg));
    auto waited = wait_while_pending(std::move(initial), what, t0, pending_deadline_sec);
    if (!waited.ok()) {
        return {std::move(waited).error(), false, std::nullopt};
    }
    Bytes rx = std::move(waited).value();

    if (rx.empty()) {
        return {Error::timeout(std::string{what} + ": no reply"), false, std::nullopt};
    }

    const auto sid_res = proto::read_u8(rx, 0U);
    if (!sid_res.ok()) {
        return {sid_res.error(), false, std::nullopt};
    }
    const std::uint8_t sid = sid_res.value();

    if (sid == 0x7FU) {
        if (rx.size() >= 3U) {
            const auto nrc_res = proto::read_u8(rx, 2U);
            const std::uint8_t nrc = nrc_res.ok() ? nrc_res.value() : 0U;
            return {
                Error::protocol(std::string{what} + ": ECU negative response NRC " + hex_byte(nrc)),
                true,
                nrc,
            };
        }
        return {
            Error::protocol(
                std::string{what} + ": truncated ECU negative response [" + hex_bytes(rx) + "]"),
            true,
            std::nullopt,
        };
    }

    if (expect_sid.has_value() && sid != *expect_sid) {
        return {
            Error::protocol(
                std::string{what} + ": unexpected reply SID " + hex_byte(sid) +
                " (expected " + hex_byte(*expect_sid) + ")"),
            false,
            std::nullopt,
        };
    }

    return {std::move(rx), false, std::nullopt};
}

Result<Bytes> DiagSession::exchange(
    std::span<const std::uint8_t> msg,
    std::optional<std::uint8_t> expect_sid,
    std::string_view what,
    double pending_deadline_sec) {
    return exchange_detailed(msg, expect_sid, what, pending_deadline_sec).result;
}

Result<FastTimingStatus> DiagSession::apply_fast_timing() {
    fast_timing_generation_.reset();

    // 1. Read ECU allowable timing limits: 83 00 -> C3 00 <P2min P2max P3min P3max P4min>.
    const Bytes read_req = proto::f_access_timing_read_limits();
    auto read_res = exchange_detailed(read_req, std::uint8_t{0xC3U}, "read timing limits", kFastTimingDeadlineSec);

    Bytes limits;
    if (!read_res.result.ok()) {
        const ErrorKind kind = read_res.result.error().kind;
        if (kind == ErrorKind::Aborted || kind == ErrorKind::DeviceOpen) {
            return std::move(read_res.result).error();
        }
        say("  fast timing: 83 00 got no C3 (" + read_res.result.error().message + ") -- keeping default timing");
        return FastTimingStatus::Unsupported;
    }

    const Bytes& read_reply = read_res.result.value();
    if (read_reply.size() >= 7U) {
        limits.reserve(5U);
        for (std::size_t i = 2U; i < 7U; ++i) {
            const auto b = proto::read_u8(read_reply, i);
            if (!b.ok()) {
                return FastTimingStatus::Unsupported;
            }
            limits.push_back(b.value());
        }
        say("  fast timing: 83 00 -> C3 limits [" + hex_bytes(limits) + "]");
    } else {
        limits.assign(kFastTimingFallbackLimits.begin(), kFastTimingFallbackLimits.end());
        say("  fast timing: 83 00 -> short C3 (" + std::to_string(read_reply.size()) +
            " B) [" + hex_bytes(read_reply) + "]; using fallback [" + hex_bytes(limits) + "]");
    }

    // 2. Echo limits back via 83 03 <limits> -> C3.
    const Bytes set_req = proto::f_access_timing_set(limits);
    auto set_res = exchange_detailed(set_req, std::uint8_t{0xC3U}, "set fast timing", kFastTimingDeadlineSec);
    if (set_res.result.ok()) {
        fast_timing_generation_ = channel_generation_;
        fast_timing_attempted_generation_ = channel_generation_;
        say("  fast timing engaged: 83 03 [" + hex_bytes(limits) + "] -> C3");
        return FastTimingStatus::Engaged;
    }

    const ErrorKind set_kind = set_res.result.error().kind;
    if (set_kind == ErrorKind::Aborted || set_kind == ErrorKind::DeviceOpen) {
        return std::move(set_res.result).error();
    }

    say("  fast timing not engaged: 83 03 [" + hex_bytes(limits) + "] -> " +
        set_res.result.error().message + " (keeping default timing)");
    return FastTimingStatus::Unsupported;
}

Result<FastTimingStatus> DiagSession::enable_fast_timing() {
    fast_timing_enabled_ = false;
    fast_timing_generation_.reset();
    fast_timing_attempted_generation_.reset();

    auto conn = reconnect("fast timing");
    if (!conn.ok()) {
        return Error::make(
            conn.error().kind,
            "TP2.0 channel not up (no ECU / ignition off?): " + conn.error().message);
    }
    MED9_TRY(status, apply_fast_timing());
    // Sticky only when the ECU engaged it: an ECU that refused it is not asked again.
    fast_timing_enabled_ = (status == FastTimingStatus::Engaged);
    return status;
}

Done DiagSession::reapply_fast_timing_if_stale() {
    if (aborted()) {
        return Error::aborted("Aborted before fast timing reapply");
    }
    if (fast_timing_enabled_ &&
        channel_generation_ > 0U &&
        fast_timing_generation_ != std::optional<std::uint32_t>{channel_generation_} &&
        fast_timing_attempted_generation_ != std::optional<std::uint32_t>{channel_generation_}) {
        auto applied = apply_fast_timing();
        if (!applied.ok()) {
            return std::move(applied).error();
        }
        fast_timing_attempted_generation_ = channel_generation_;
    }
    return ok();
}

Result<std::optional<std::vector<MeasuringField>>> DiagSession::fields_for_group(
    std::uint8_t group,
    std::span<const std::uint8_t> reply) {
    auto parsed = parse_measuring_reply(reply);
    if (!parsed.ok()) {
        return std::optional<std::vector<MeasuringField>>{std::nullopt};
    }
    if (parsed.value().group == group) {
        return std::optional<std::vector<MeasuringField>>{std::move(parsed).value().fields};
    }

    say("  measuring: stale reply for group " + std::to_string(parsed.value().group) +
        " while reading group " + std::to_string(group) + "; reading next queued reply");
    if (aborted()) {
        return Error::aborted("measuring: aborted during stale-group resync");
    }
    const double t0 = clock_.now_sec();
    Bytes next = proto::strip_kwp_header(tx_.recv());
    if (aborted()) {
        return Error::aborted("measuring: aborted during stale-group resync");
    }
    if (is_response_pending(next)) {
        auto waited = wait_while_pending(std::move(next), "measuring", t0, kMeasureDeadlineSec);
        if (!waited.ok()) {
            if (waited.error().kind == ErrorKind::Aborted) {
                return std::move(waited).error();
            }
            return std::optional<std::vector<MeasuringField>>{std::nullopt};
        }
        next = std::move(waited).value();
    }
    auto next_parsed = parse_measuring_reply(next);
    if (next_parsed.ok() && next_parsed.value().group == group) {
        return std::optional<std::vector<MeasuringField>>{std::move(next_parsed).value().fields};
    }
    return std::optional<std::vector<MeasuringField>>{std::nullopt};
}

Result<std::vector<MeasuringGroup>> DiagSession::read_measuring_blocks(
    std::span<const std::uint8_t> groups) {
    const FastPollScope fast_poll(tx_);

    if (aborted()) {
        return Error::aborted("Aborted during measuring");
    }

    std::vector<MeasuringGroup> out;
    out.reserve(groups.size());

    bool reconnected = false;
    MED9_TRY_DONE(reapply_fast_timing_if_stale());

    for (const std::uint8_t group : groups) {
        if (aborted()) {
            return Error::aborted("Aborted during measuring");
        }
        const auto req = measuring_request(group);
        auto reply = exchange_detailed(req, std::uint8_t{0x61U}, "measuring", kMeasureDeadlineSec);

        if (!reply.result.ok()) {
            const ErrorKind kind = reply.result.error().kind;
            if (kind == ErrorKind::Aborted || kind == ErrorKind::DeviceOpen) {
                return std::move(reply.result).error();
            }
            if (reply.is_nrc && reply.nrc.has_value()) {
                // ECU answered and does not serve this group; channel is healthy, skip it.
                continue;
            }
            if (!reconnected) {
                reconnected = true;
                const auto rec = reconnect("measuring");
                if (!rec.ok()) {
                    if (rec.error().kind == ErrorKind::DeviceOpen ||
                        rec.error().kind == ErrorKind::Aborted) {
                        return rec.error();
                    }
                    break;
                }
                MED9_TRY_DONE(reapply_fast_timing_if_stale());
                reply = exchange_detailed(req, std::uint8_t{0x61U}, "measuring", kMeasureDeadlineSec);
                if (!reply.result.ok()) {
                    const ErrorKind retry_kind = reply.result.error().kind;
                    if (retry_kind == ErrorKind::Aborted || retry_kind == ErrorKind::DeviceOpen) {
                        return std::move(reply.result).error();
                    }
                }
            }
        }

        if (reply.result.ok()) {
            MED9_TRY(fields, fields_for_group(group, reply.result.value()));
            if (fields.has_value()) {
                out.push_back(MeasuringGroup{group, std::move(*fields)});
            }
        }
    }

    return out;
}

} // namespace med9::diag
