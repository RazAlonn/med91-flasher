#include "flasher.hpp"

#include "checksum.hpp"
#include "private/coderobert.hpp"
#include "private/wire.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

namespace med9::flash {

namespace {

inline constexpr std::size_t kCalBootDescStart = 0x1C0100U;
inline constexpr std::size_t kCalBootDescLen = 0x40U;

// LIDs and exact order read on a live MED9.1 ECU:
// 0x86 (ASAM id) -> 0x92 (Bosch SW) -> 0x94 (Bosch HW) -> 0x9B (VW part number) -> 0x9C (status).
inline constexpr std::array<std::uint8_t, 5> kIdentLids = {
    0x86U, 0x92U, 0x94U, 0x9BU, 0x9CU,
};

struct FastPollGuard {
    Transport& tx;
    explicit FastPollGuard(Transport& t) : tx(t) { tx.set_fast_poll(true); }
    ~FastPollGuard() { tx.set_fast_poll(false); }
    FastPollGuard(const FastPollGuard&) = delete;
    FastPollGuard& operator=(const FastPollGuard&) = delete;
};

std::string format_hex2(std::uint8_t v) {
    char buf[8] = {};
    std::snprintf(buf, sizeof(buf), "0x%02X", static_cast<unsigned int>(v));
    return std::string{buf};
}

std::string format_hex2_lower(std::uint8_t v) {
    char buf[8] = {};
    std::snprintf(buf, sizeof(buf), "0x%02x", static_cast<unsigned int>(v));
    return std::string{buf};
}

std::string format_hex6(std::size_t addr) {
    char buf[24] = {};
    std::snprintf(buf, sizeof(buf), "0x%06X", static_cast<unsigned int>(addr));
    return std::string{buf};
}

std::string format_hex8(std::uint32_t v) {
    char buf[24] = {};
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(v));
    return std::string{buf};
}

std::string format_secs_int(double secs) {
    char buf[32] = {};
    std::snprintf(buf, sizeof(buf), "%.0f", secs);
    return std::string{buf};
}

std::string join_strings(const std::vector<std::string>& items, std::string_view sep) {
    std::string out;
    for (std::size_t i = 0U; i < items.size(); ++i) {
        if (i > 0U) {
            out.append(sep);
        }
        out.append(items.at(i));
    }
    return out;
}

std::string reconnect_label(ReconnectReason reason, std::string_view diag_label) {
    switch (reason) {
        case ReconnectReason::Initial:
            return "initial";
        case ReconnectReason::AfterProgramming:
            return "post-10 85";
        case ReconnectReason::AfterErase:
            return "post-erase";
        case ReconnectReason::Diagnostic:
            return diag_label.empty() ? std::string{"diagnostic"} : std::string{diag_label};
    }
    return "unknown";
}

bool is_busy_routine_nrc(std::optional<std::uint8_t> nrc) noexcept {
    if (!nrc.has_value()) {
        return false;
    }
    const std::uint8_t c = *nrc;
    return c == 0x21U || c == 0x22U || c == 0x23U || c == 0x31U || c == 0x78U;
}

bool is_busy_reissue_nrc(std::optional<std::uint8_t> nrc) noexcept {
    if (!nrc.has_value()) {
        return false;
    }
    const std::uint8_t c = *nrc;
    return c == 0x21U || c == 0x22U || c == 0x23U || c == 0x78U;
}

std::string hex_compact(std::span<const std::uint8_t> bytes) {
    std::string out;
    out.reserve(bytes.size() * 2U);
    char buf[4] = {};
    for (const std::uint8_t b : bytes) {
        std::snprintf(buf, sizeof(buf), "%02x", static_cast<unsigned int>(b));
        out.append(buf);
    }
    return out;
}

std::string_view cal_stage_failure_narration(CalStage stage) noexcept {
    switch (stage) {
        case CalStage::Untouched:
            return "  FLASH STOPPED: the ECU refused the erase, so no data was written. "
                   "The bootloader and OS are untouched. Check the cable and battery, then re-run the flash.";
        case CalStage::EraseMayHaveRun:
            return "  FLASH STOPPED AFTER THE ERASE REQUEST, BEFORE ANY WRITE. The calibration may be erased, "
                   "so the ECU may not start until a flash completes -- but the bootloader and OS are untouched, "
                   "so this is recoverable. Keep the battery on a charger, leave the cable connected, and re-run the flash.";
        case CalStage::WriteStarted:
            return "  FLASH INTERRUPTED AFTER ERASE STARTED. The calibration sector is partially written and the ECU "
                   "will not start yet -- but the bootloader and OS are untouched, so this is recoverable. Keep the "
                   "battery on a charger, leave the cable connected, and re-run the flash.";
    }
    return "";
}

std::string_view cal_stage_abort_narration(CalStage stage) noexcept {
    switch (stage) {
        case CalStage::Untouched:
            return "  OPERATOR ABORT before the erase ran: no data was written. The bootloader and OS are untouched.";
        case CalStage::EraseMayHaveRun:
            return "  OPERATOR ABORT AFTER THE ERASE REQUEST, BEFORE ANY WRITE. The calibration may be erased, "
                   "so the ECU may not start yet -- but the bootloader and OS are untouched, so this is recoverable. "
                   "Keep the battery on a charger, leave the cable connected, and re-run the flash.";
        case CalStage::WriteStarted:
            return "  OPERATOR ABORT AFTER ERASE. The calibration sector is partially written and the ECU will not "
                   "start yet -- but the bootloader and OS are untouched, so this is recoverable. Keep the battery "
                   "on a charger, leave the cable connected, and re-run the flash.";
    }
    return "";
}

std::string cal_stage_failure_error(CalStage stage, std::string_view cause) {
    switch (stage) {
        case CalStage::Untouched:
            return "flash stopped before any write (" + std::string{cause} +
                   ") -- the ECU refused the erase, nothing was written. Recoverable: re-run the flash (bootloader and OS intact).";
        case CalStage::EraseMayHaveRun:
            return "flash stopped after the erase request, before any write (" + std::string{cause} +
                   ") -- calibration may be erased, not written. Recoverable: re-run the flash (bootloader and OS intact).";
        case CalStage::WriteStarted:
            return "flash interrupted after erase (" + std::string{cause} +
                   ") -- calibration partially written. Recoverable: re-run the flash (bootloader and OS intact).";
    }
    return std::string{cause};
}

Error checksum_result_refused(std::optional<std::uint8_t> code) {
    const std::string code_text =
        code.has_value() ? format_hex2(*code) : std::string{"truncated"};
    const std::string meaning =
        (code == std::optional<std::uint8_t>{0x40U}) ? " (0x40 = the CRC did not match)" : "";
    return Error::protocol(
        "ECU-side checksum FAILED: the ECU refused it with NRC " + code_text + meaning +
        " -- the written calibration did NOT verify on the ECU. Recoverable: re-run the flash "
        "(bootloader and OS intact). Do NOT power-cycle expecting it to run.");
}

Error checksum_request_refused(std::optional<std::uint8_t> code) {
    const std::string code_text =
        code.has_value() ? format_hex2(*code) : std::string{"truncated"};
    return Error::protocol(
        "ECU-side checksum FAILED to run: the ECU refused the 31 C5 check request with NRC " +
        code_text +
        ", so it never checked the written calibration and the write is NOT verified. Recoverable: "
        "re-run the flash (bootloader and OS intact). Do NOT power-cycle expecting it to run.");
}

inline constexpr std::string_view kC5VerdictNotSeen =
    "  checksum poll not answered. Every 0x76 transfer block was ACKed and the offline CRC gate "
    "passed, so the data was transferred OK -- but the ECU's own 0xC5 verdict was NOT seen. "
    "Check the engine starts and runs after a key cycle before trusting the flash.";

} // namespace

// --- Offline image validation & advisory scanners ---

std::optional<std::string> cal_boot_descriptor_warning(std::span<const std::uint8_t> bin) {
    if (bin.size() < kCalBootDescStart + kCalBootDescLen) {
        return std::nullopt;
    }
    const auto area = bin.subspan(kCalBootDescStart, kCalBootDescLen);
    const bool all_blank = std::all_of(area.begin(), area.end(), [](std::uint8_t b) {
        return b == 0xFFU;
    });
    if (all_blank) {
        return std::nullopt;
    }
    return std::string{
        "This file has data at 0x1C0100, inside the calibration, where stock files are blank. "
        "At power-up the ECU's boot code reads this area first, and a valid block there makes it "
        "run code from the calibration. That could stop the ECU starting or accepting a re-flash. "
        "Write it only if you know this file is meant to have it."};
}

std::vector<ByteSpan> out_of_scope_data(std::span<const std::uint8_t> bin) {
    std::vector<ByteSpan> spans;
    if (bin.size() != wire::kBinSize) {
        return spans;
    }

    const std::size_t lo = static_cast<std::size_t>(wire::kCalEnd);
    const auto region = bin.subspan(lo, wire::kBinSize - lo);
    std::optional<std::size_t> run_start;

    for (std::size_t i = 0U; i < region.size(); ++i) {
        const std::uint8_t b = region.subspan(i, 1U).front();
        const bool meaningful = (b != 0x00U && b != 0xFFU);
        if (meaningful && !run_start.has_value()) {
            run_start = i;
        } else if (!meaningful && run_start.has_value()) {
            spans.push_back(ByteSpan{lo + *run_start, i - *run_start});
            run_start.reset();
        }
    }
    if (run_start.has_value()) {
        spans.push_back(ByteSpan{lo + *run_start, region.size() - *run_start});
    }
    return spans;
}

Result<PreparedCal> prepare_cal(std::span<const std::uint8_t> raw_image) {
    if (raw_image.size() != wire::kBinSize) {
        return Error::invalid_input(
            "Expected a 2 MB binary (" + std::to_string(wire::kBinSize) + " bytes), got " +
            std::to_string(raw_image.size()) + " bytes.");
    }

    auto corrected = checksum::correct(raw_image);
    if (!corrected.ok()) {
        return Error::invalid_input("Not a flashable MED9.1 image: " + corrected.error().message);
    }
    auto fixed = std::move(corrected).value();

    std::vector<std::string> advisories;
    if (auto boot_warn = cal_boot_descriptor_warning(fixed.image); boot_warn.has_value()) {
        advisories.push_back(std::move(*boot_warn));
    }

    const std::vector<ByteSpan> oos = out_of_scope_data(fixed.image);
    if (!oos.empty()) {
        std::size_t total_bytes = 0U;
        for (const ByteSpan& sp : oos) {
            total_bytes += sp.length;
        }
        advisories.push_back(
            "This file has " + std::to_string(total_bytes) + " non-blank bytes across " +
            std::to_string(oos.size()) + " region(s) in 0x1F0000..0x200000 (first at " +
            format_hex6(oos.front().start) +
            "), outside the calibration area this tool writes (0x1C0000..0x1F0000). "
            "Those bytes will not be written.");
    }

    return PreparedCal{std::move(fixed.image), fixed.changed.size(), std::move(advisories)};
}

std::string_view wedge_hint(const VoltageReading& voltage) noexcept {
    switch (voltage.kind) {
        case VoltageKind::Millivolts:
            if (voltage.millivolts > 0U) {
                return " -- the interface is connected and the OBD line is powered, but the ECU "
                       "channel will not open. Unplug and replug the USB cable, then retry.";
            }
            return " -- no voltage on the OBD line: switch the ignition ON and check the OBD "
                   "cable, then retry.";
        case VoltageKind::Unavailable:
        case VoltageKind::ReadFailed:
            return "";
    }
    return "";
}

// --- Med9Flasher session layer ---

Med9Flasher::Med9Flasher(Transport& transport, Clock& clock, FlashCallbacks callbacks)
    : tx_(transport),
      clock_(clock),
      callbacks_(std::move(callbacks)) {}

bool Med9Flasher::aborted() const noexcept {
    return callbacks_.abort_flag != nullptr &&
           callbacks_.abort_flag->load(std::memory_order_seq_cst);
}

void Med9Flasher::say(std::string_view msg) {
    if (callbacks_.log) {
        callbacks_.log(msg);
    }
}

void Med9Flasher::report_progress(double frac, std::string_view msg) {
    if (callbacks_.progress) {
        callbacks_.progress(frac, msg);
    }
}

void Med9Flasher::record_frame(
    std::string_view what,
    std::span<const std::uint8_t> tx,
    std::span<const std::uint8_t> rx,
    double t0_sec) {
    if (!callbacks_.frame_log) {
        return;
    }
    std::optional<std::uint8_t> nrc;
    if (rx.size() >= 3U && rx[0] == 0x7FU) {
        nrc = rx[2];
    }
    FrameRecord rec;
    rec.what = std::string{what};
    rec.tx.assign(tx.begin(), tx.end());
    rec.rx.assign(rx.begin(), rx.end());
    rec.nrc = nrc;
    rec.ms = (clock_.now_sec() - t0_sec) * 1000.0;
    callbacks_.frame_log(rec);
}

Med9Flasher::DetailedExchange Med9Flasher::exchange_detailed(
    std::span<const std::uint8_t> msg,
    std::optional<std::uint8_t> expect_sid,
    std::string_view what,
    double pending_deadline_sec) {
    last_nrc_.reset();
    if (aborted()) {
        return DetailedExchange{
            Error::aborted(std::string{what} + ": operator aborted -- recoverable (bootloader and OS intact)"),
            false,
            false,
            std::nullopt,
        };
    }
    const double t0 = clock_.now_sec();
    // Strip leading KWP 80 LL framing (e.g. car-observed 80 03 7F 10 78 -> 7F 10 78).
    Bytes resp = proto::strip_kwp_header(tx_.send(msg));
    if (resp.empty() && tx_.device_lost()) {
        record_frame(what, msg, resp, t0);
        return DetailedExchange{
            Error::device_open(std::string{what} + ": OpenPort 2.0 cable disconnected"),
            false,
            false,
            std::nullopt,
        };
    }

    const double end = clock_.now_sec() + pending_deadline_sec;
    double last_rx = clock_.now_sec();
    bool answered = false;
    bool gap_break = false;

    for (;;) {
        if (resp.size() > 2U && resp.at(0) == 0x7FU && resp.at(2) == 0x78U) {
            answered = true;
            last_rx = clock_.now_sec();
            if (clock_.now_sec() >= end) {
                break;
            }
            if (aborted()) {
                record_frame(what, msg, resp, t0);
                return DetailedExchange{
                    Error::aborted(std::string{what} + ": operator aborted -- recoverable (bootloader and OS intact)"),
                    answered,
                    false,
                    std::nullopt,
                };
            }
            clock_.sleep_sec(kPollGapSec);
            resp = proto::strip_kwp_header(tx_.recv());
            if (resp.empty() && tx_.device_lost()) {
                record_frame(what, msg, resp, t0);
                return DetailedExchange{
                    Error::device_open(std::string{what} + ": OpenPort 2.0 cable disconnected"),
                    answered,
                    false,
                    std::nullopt,
                };
            }
            continue;
        }
        if (resp.empty()) {
            const double now = clock_.now_sec();
            if (now >= end) {
                break;
            }
            if ((now - last_rx) >= kRecvGapToleranceSec) {
                gap_break = true;
                break;
            }
            if (aborted()) {
                record_frame(what, msg, resp, t0);
                return DetailedExchange{
                    Error::aborted(std::string{what} + ": operator aborted -- recoverable (bootloader and OS intact)"),
                    answered,
                    false,
                    std::nullopt,
                };
            }
            clock_.sleep_sec(kPollGapSec);
            resp = proto::strip_kwp_header(tx_.recv());
            if (resp.empty() && tx_.device_lost()) {
                record_frame(what, msg, resp, t0);
                return DetailedExchange{
                    Error::device_open(std::string{what} + ": OpenPort 2.0 cable disconnected"),
                    answered,
                    false,
                    std::nullopt,
                };
            }
            continue;
        }
        break;
    }

    record_frame(what, msg, resp, t0);
    if (!resp.empty()) {
        answered = true;
    }

    if (resp.empty()) {
        std::string detail;
        if (gap_break) {
            detail = " -- gave up after " + format_secs_int(kRecvGapToleranceSec) +
                     "s of continuous silence (gap tolerance), not the " +
                     format_secs_int(pending_deadline_sec) + "s step deadline";
        }
        return DetailedExchange{
            Error::timeout(std::string{what} + ": no response from ECU (channel dropped?)" + detail),
            answered,
            false,
            std::nullopt,
        };
    }

    if (resp.size() > 2U && resp.at(0) == 0x7FU && resp.at(2) == 0x78U) {
        return DetailedExchange{
            Error::timeout(std::string{what} + ": ECU still busy (0x78) after " + format_secs_int(pending_deadline_sec) + "s"),
            answered,
            false,
            std::nullopt,
        };
    }

    if (resp.at(0) == 0x7FU) {
        const std::optional<std::uint8_t> nrc =
            (resp.size() > 2U) ? std::optional<std::uint8_t>{resp.at(2)} : std::nullopt;
        last_nrc_ = nrc;
        const std::string nrc_text = nrc.has_value() ? format_hex2_lower(*nrc) : std::string{"?"};
        return DetailedExchange{
            Error::protocol(std::string{what} + ": ECU refused (NRC " + nrc_text + ")"),
            answered,
            true,
            nrc,
        };
    }

    if (expect_sid.has_value() && resp.at(0) != *expect_sid) {
        return DetailedExchange{
            Error::protocol(
                std::string{what} + ": unexpected resp " + format_hex2(resp.at(0)) +
                " (wanted " + format_hex2(*expect_sid) + ")"),
            answered,
            false,
            std::nullopt,
        };
    }

    return DetailedExchange{std::move(resp), answered, false, std::nullopt};
}

Result<Bytes> Med9Flasher::exchange(
    std::span<const std::uint8_t> msg,
    std::optional<std::uint8_t> expect_sid,
    std::string_view what,
    double pending_deadline_sec) {
    return exchange_detailed(msg, expect_sid, what, pending_deadline_sec).result;
}

Med9Flasher::DetailedExchange Med9Flasher::poll_routine_detailed(
    std::uint8_t rid,
    std::string_view what,
    double deadline_sec) {
    FastPollGuard fast_poll(tx_);
    const double end = clock_.now_sec() + deadline_sec;
    bool saw_reply = false;

    const std::string poll_what = "poll " + std::string{what};
    const Bytes req = wire::f_routine_results(rid);

    while (clock_.now_sec() < end) {
        if (aborted()) {
            return DetailedExchange{
                Error::aborted(
                    "operator aborted while polling " + std::string{what} +
                    " -- recoverable: re-run (bootloader and OS intact)"),
                saw_reply,
                false,
                std::nullopt,
            };
        }
        tx_.keep_alive();
        if (tx_.device_lost()) {
            return DetailedExchange{
                Error::device_open(std::string{what} + ": OpenPort 2.0 cable disconnected"),
                saw_reply,
                false,
                std::nullopt,
            };
        }
        DetailedExchange ex = exchange_detailed(req, std::nullopt, poll_what, 0.0);
        saw_reply = saw_reply || ex.answered;

        if (!ex.result.ok()) {
            if (ex.result.error().kind == ErrorKind::Aborted ||
                ex.result.error().kind == ErrorKind::DeviceOpen) {
                return ex;
            }
            if (ex.is_nrc) {
                saw_reply = true;
                if (is_busy_routine_nrc(ex.nrc)) {
                    clock_.sleep_sec(kPollGapSec);
                    continue;
                }
                return DetailedExchange{
                    Error::protocol(std::string{what} + ": routine failed (" + ex.result.error().message + ")"),
                    true,
                    true,
                    ex.nrc,
                };
            }
            clock_.sleep_sec(kPollGapSec);
            continue;
        }

        Bytes resp = std::move(ex.result).value();
        if (!resp.empty()) {
            saw_reply = true;
        }
        if (resp.size() >= 2U && resp.at(0) == 0x73U && resp.at(1) == rid) {
            const std::optional<std::uint8_t> status =
                (resp.size() > 2U) ? std::optional<std::uint8_t>{resp.at(2)} : std::nullopt;
            if (status == std::optional<std::uint8_t>{0x22U} ||
                status == std::optional<std::uint8_t>{0x23U}) {
                clock_.sleep_sec(kPollGapSec);
                continue;
            }
            return DetailedExchange{std::move(resp), true, false, std::nullopt};
        }
        clock_.sleep_sec(kPollGapSec);
    }

    const std::string reason = saw_reply
        ? " (the ECU kept answering but never reported completion)"
        : " (no reply seen for the whole budget -- the TP2.0 channel likely dropped)";
    return DetailedExchange{
        Error::timeout(
            std::string{what} + ": routine " + format_hex2(rid) + " did not complete in " +
            format_secs_int(deadline_sec) + "s" + reason),
        saw_reply,
        false,
        std::nullopt,
    };
}

Result<Bytes> Med9Flasher::poll_routine(std::uint8_t rid, std::string_view what, double deadline_sec) {
    return poll_routine_detailed(rid, what, deadline_sec).result;
}

Done Med9Flasher::reconnect(ReconnectReason reason, std::string_view diag_label) {
    const std::string label = reconnect_label(reason, diag_label);
    if (reason == ReconnectReason::Initial) {
        tx_.reset_channel();
        ecu_ident_.clear();
        ecu_ident_lids_.clear();
    }

    std::string last_err;
    const bool first_at_once =
        (reason == ReconnectReason::Initial) || (reason == ReconnectReason::Diagnostic);

    for (std::uint32_t i = 0U; i < kReconnectTries; ++i) {
        if (aborted()) {
            return Error::aborted(
                "operator aborted while reconnecting (" + label +
                ") -- recoverable (bootloader and OS intact)");
        }
        if (!(i == 0U && first_at_once)) {
            clock_.sleep_sec(kReconnectGapSec);
            if (aborted()) {
                return Error::aborted(
                    "operator aborted while reconnecting (" + label +
                    ") -- recoverable (bootloader and OS intact)");
            }
        }
        auto setup = tx_.channel_setup();
        if (setup.ok()) {
            channel_generation_ = setup.value().generation;
            if (reason == ReconnectReason::Initial) {
                if (i > 0U) {
                    say("  linked to ECU on attempt " + std::to_string(i + 1U));
                }
            } else {
                say("  reconnected (" + label + ") on attempt " + std::to_string(i + 1U));
            }
            return ok();
        }
        if (setup.error().kind == ErrorKind::DeviceOpen ||
            setup.error().kind == ErrorKind::Aborted) {
            return std::move(setup).error();
        }
        last_err = setup.error().message;
        if (((i + 1U) % 3U) == 0U) {
            say("    ...still reconnecting (" + label + ") " + std::to_string(i + 1U) + "/" +
                std::to_string(kReconnectTries));
        }
    }

    const std::string_view hint =
        (reason == ReconnectReason::Initial) ? wedge_hint(tx_.read_voltage()) : std::string_view{};
    return Error::link("could not reconnect (" + label + "): " + last_err + std::string{hint});
}

Bytes Med9Flasher::read_ecu_ident() {
    Bytes chunks;
    std::vector<IdentLid> per_lid;
    for (const std::uint8_t lid : kIdentLids) {
        if (aborted()) {
            break;
        }
        auto r = exchange(
            proto::f_read_id(lid),
            0x5AU,
            "read id " + format_hex2(lid),
            35.0);
        if (r.ok()) {
            const Bytes& resp = r.value();
            if (resp.size() > 2U && resp.at(1) == lid) {
                if (!chunks.empty()) {
                    chunks.push_back(0x00U);
                }
                chunks.insert(chunks.end(), resp.begin() + 2, resp.end());
                per_lid.push_back(IdentLid{lid, Bytes(resp.begin() + 2, resp.end())});
            }
        } else if (r.error().kind == ErrorKind::DeviceOpen) {
            break;
        }
    }
    if (!per_lid.empty()) {
        ecu_ident_ = chunks;
        ecu_ident_lids_ = std::move(per_lid);
    }
    return chunks;
}

Result<std::uint32_t> Med9Flasher::security_access(bool quiet) {
    if (aborted()) {
        return Error::aborted(
            "operator aborted before security access -- recoverable (bootloader and OS intact)");
    }
    MED9_TRY(seed_resp, exchange(wire::f_request_seed(), 0x67U, "request seed", 35.0));
    if (seed_resp.size() < 6U) {
        return Error::protocol(
            "request seed: short reply (" + std::to_string(seed_resp.size()) +
            " bytes, need 6: 67 01 + 4-byte seed)");
    }
    if (seed_resp.at(1) != 0x01U) {
        return Error::protocol(
            "request seed: unexpected subfunction " + format_hex2(seed_resp.at(1)) +
            " (expected 0x01)");
    }
    MED9_TRY(seed, proto::read_be32(seed_resp, 2U));
    if (seed == 0U) {
        if (!quiet) {
            say("  seed=0 -> already unlocked");
        }
        return std::uint32_t{0U};
    }
    clock_.sleep_sec(kSeedGapSec);
    const std::uint32_t key = wire::sa2_key(seed);
    MED9_TRY(key_resp, exchange(wire::f_send_key(key), 0x67U, "send key", 35.0));
    if (key_resp.size() < 2U || key_resp.at(1) != 0x02U) {
        return Error::protocol(
            "send key: unexpected reply (" + hex_compact(key_resp) + ", expected 67 02)");
    }
    if (!quiet) {
        say("  security access OK (seed=" + format_hex8(seed) + ")");
    }
    return key;
}

Done Med9Flasher::reconnect_and_reauth(ReconnectReason reason) {
    if (aborted()) {
        return Error::aborted(
            "operator aborted before reconnecting (" + reconnect_label(reason, {}) +
            ") -- recoverable (bootloader and OS intact)");
    }
    MED9_TRY_DONE(reconnect(reason));
    if (aborted()) {
        return Error::aborted(
            "operator aborted after reconnecting (" + reconnect_label(reason, {}) +
            ") -- recoverable (bootloader and OS intact)");
    }
    (void)read_ecu_ident();
    if (aborted()) {
        return Error::aborted(
            "operator aborted during re-identification (" + reconnect_label(reason, {}) +
            ") -- recoverable (bootloader and OS intact)");
    }
    auto auth = security_access(true);
    if (auth.ok()) {
        return ok();
    }
    if (auth.error().kind == ErrorKind::Aborted || last_nrc_.has_value()) {
        return std::move(auth).error();
    }
    if (aborted()) {
        return Error::aborted(
            "operator aborted before reconnect retry (" + reconnect_label(reason, {}) +
            ") -- recoverable (bootloader and OS intact)");
    }
    say("  re-auth after reconnecting (" + reconnect_label(reason, {}) + ") got no answer (" +
        auth.error().message + "); the new channel carries no traffic -- reconnecting once more");
    MED9_TRY_DONE(reconnect(reason));
    if (aborted()) {
        return Error::aborted(
            "operator aborted after reconnect retry (" + reconnect_label(reason, {}) +
            ") -- recoverable (bootloader and OS intact)");
    }
    (void)read_ecu_ident();
    if (aborted()) {
        return Error::aborted(
            "operator aborted during re-identification retry (" + reconnect_label(reason, {}) +
            ") -- recoverable (bootloader and OS intact)");
    }
    MED9_TRY(retry_key, security_access(true));
    (void)retry_key;
    return ok();
}

void Med9Flasher::check_identity(
    std::span<const std::uint8_t> corrected_bin,
    std::span<const std::uint8_t> ident) {
    const std::vector<std::string> bin_pns = proto::vw_part_numbers(corrected_bin);
    const std::vector<std::string> ecu_pns = proto::vw_part_numbers(ident);

    if (ecu_pns.empty()) {
        say("  NOTE: ECU returned no readable VW part number -- no wrong-car cross-check possible (advisory; flash not blocked).");
        return;
    }
    if (bin_pns.empty()) {
        say("  NOTE: this image carries no recognizable VW part number to match against the ECU (" +
            join_strings(ecu_pns, ", ") + ") -- no cross-check possible (advisory).");
        return;
    }

    std::vector<std::string_view> bin_bases;
    bin_bases.reserve(bin_pns.size());
    for (const std::string& pn : bin_pns) {
        bin_bases.push_back(proto::vw_pn_base(pn));
    }

    bool mismatched = false;
    for (const std::string& epn : ecu_pns) {
        const std::string_view base = proto::vw_pn_base(epn);
        if (std::find(bin_bases.begin(), bin_bases.end(), base) == bin_bases.end()) {
            mismatched = true;
            break;
        }
    }

    if (mismatched) {
        say("  WARNING: part-number MISMATCH -- ECU is " + join_strings(ecu_pns, ", ") +
            " but this bin is for " + join_strings(bin_pns, ", ") +
            ". Flashing anyway (advisory only, not blocked) -- make sure this is intentional.");
    } else {
        say("  identity OK: ECU " + join_strings(ecu_pns, ", ") + " matches bin " +
            join_strings(bin_pns, ", "));
    }
}

Done Med9Flasher::flash_region(
    std::uint32_t start,
    std::uint32_t end_excl,
    std::span<const std::uint8_t> data,
    double p_lo,
    double p_hi) {
    const std::uint32_t size = end_excl - start;
    const Bytes payload = coderobert::build_region_buffer(data);
    const std::vector<Bytes> frames = coderobert::transfer_data_frames(payload);
    const std::size_t nframes = frames.size();

    auto rp = [&](double frac, std::string_view msg) {
        const double clamped = std::clamp(frac, 0.0, 1.0);
        report_progress(p_lo + (p_hi - p_lo) * clamped, msg);
    };

    MED9_TRY(erase_frame, wire::f_erase(start, end_excl - 1U));
    MED9_TRY(download_frame, wire::f_request_download(start, size));

    rp(0.02,
       "ERASING " + format_hex6(start) + ".." + format_hex6(end_excl - 1U) +
           " (do NOT disconnect)...");

    bool erase_reset = false;
    bool erase_confirmed = false;
    bool erase_send_failed = false;

    // From here the erase may run unless the ECU explicitly refuses with an NRC.
    cal_stage_ = CalStage::EraseMayHaveRun;
    DetailedExchange erase_ex = exchange_detailed(erase_frame, 0x71U, "erase", kEraseDeadlineSec);
    if (erase_ex.result.ok()) {
        const Bytes& erase_resp = erase_ex.result.value();
        if (erase_resp.size() < 2U || erase_resp.at(1) != 0xC4U) {
            return Error::protocol(
                "erase: unexpected 0x71 routine ID (" + hex_compact(erase_resp) +
                ", expected 0xC4)");
        }
        DetailedExchange poll_ex = poll_routine_detailed(0xC4U, "erase", kEraseDeadlineSec);
        if (poll_ex.result.ok()) {
            const Bytes& res = poll_ex.result.value();
            const std::uint8_t status = (res.size() > 2U) ? res.at(2) : 0xFFU;
            if (status != 0x00U && status != 0x40U) {
                return Error::protocol(
                    "erase routine reported FAILURE status " + format_hex2(status) +
                    " -- aborting before any write (calibration not yet overwritten)");
            }
            erase_confirmed = true;
            say("  erase confirmed (33 C4 status " + format_hex2(status) + ")");
        } else if (poll_ex.result.error().kind == ErrorKind::Aborted ||
                   poll_ex.result.error().kind == ErrorKind::DeviceOpen ||
                   poll_ex.is_nrc) {
            return std::move(poll_ex.result).error();
        } else {
            say("  (erase poll not answered -> the TP2.0 channel dropped during the long async "
                "erase (a transport event, not an ECU reset); will reconnect and re-verify)");
            erase_reset = true;
        }
    } else if (erase_ex.result.error().kind == ErrorKind::Aborted ||
               erase_ex.result.error().kind == ErrorKind::DeviceOpen) {
        return std::move(erase_ex.result).error();
    } else if (erase_ex.is_nrc) {
        // The ECU refused the erase request, so nothing was erased or written.
        cal_stage_ = CalStage::Untouched;
        return std::move(erase_ex.result).error();
    } else {
        erase_reset = true;
        erase_send_failed = true;
        say("  erase: no response -> the TP2.0 channel dropped during the long async erase "
            "(a transport event; erase does not reset the ECU); reconnecting and re-authenticating "
            "before re-verifying and downloading");
    }

    rp(0.10, "erase done; requesting download");

    if (aborted()) {
        return Error::aborted(
            "operator aborted after erase (before download) -- calibration erased, not written, "
            "recoverable: re-run (bootloader and OS intact)");
    }

    if (erase_reset) {
        clock_.sleep_sec(kSettleAfterEraseSec);
        MED9_TRY_DONE(reconnect_and_reauth(ReconnectReason::AfterErase));
        if (!erase_confirmed) {
            if (erase_send_failed) {
                if (aborted()) {
                    return Error::aborted(
                        "operator aborted before erase re-issue -- recoverable: re-run "
                        "(bootloader and OS intact)");
                }
                say("  re-issuing the 31 C4 erase on the fresh channel (the first erase request "
                    "was never acknowledged, so it may not have started)");
                DetailedExchange re_ex =
                    exchange_detailed(erase_frame, 0x71U, "erase (re-issue)", kEraseDeadlineSec);
                if (re_ex.result.ok()) {
                    const Bytes& re_resp = re_ex.result.value();
                    if (re_resp.size() < 2U || re_resp.at(1) != 0xC4U) {
                        return Error::protocol(
                            "erase (re-issue): unexpected 0x71 routine ID (" +
                            hex_compact(re_resp) + ", expected 0xC4)");
                    }
                } else {
                    if (re_ex.result.error().kind == ErrorKind::Aborted ||
                        re_ex.result.error().kind == ErrorKind::DeviceOpen) {
                        return std::move(re_ex.result).error();
                    }
                    if (re_ex.is_nrc) {
                        if (!is_busy_reissue_nrc(re_ex.nrc)) {
                            return std::move(re_ex.result).error();
                        }
                    } else {
                        // Refuse to poll a possibly stale 33 C4 status word.
                        return Error::link(
                            "erase could not be confirmed: neither the 0x31 C4 request nor its "
                            "re-issue was acknowledged (" + re_ex.result.error().message +
                            "), so the erase may never have run. Refusing to read a possibly stale "
                            "routine result or write the calibration. Recoverable: re-run the flash "
                            "(bootloader and OS intact).");
                    }
                }
            }

            DetailedExchange rev_ex =
                poll_routine_detailed(0xC4U, "erase re-verify", kEraseDeadlineSec);
            if (rev_ex.result.ok()) {
                const Bytes& res = rev_ex.result.value();
                const std::uint8_t status = (res.size() > 2U) ? res.at(2) : 0xFFU;
                if (status != 0x00U && status != 0x40U) {
                    return Error::protocol(
                        "post-reconnect erase re-verify reported FAILURE status " +
                        format_hex2(status) + " -- aborting before any write");
                }
                say("  erase re-confirmed after reconnect (33 C4 status " + format_hex2(status) + ")");
            } else if (rev_ex.result.error().kind == ErrorKind::Aborted ||
                       rev_ex.result.error().kind == ErrorKind::DeviceOpen ||
                       rev_ex.is_nrc) {
                return std::move(rev_ex.result).error();
            } else {
                return Error::timeout(
                    "erase could not be confirmed: the 0x31 C4 routine result went unanswered both "
                    "before and after the post-drop reconnect. Refusing to write a calibration "
                    "sector whose erase was never confirmed. Recoverable: power-cycle and re-run "
                    "the flash (bootloader and OS intact).");
            }
        }
    }

    // RequestDownload (0x34), retry-protected against a post-erase channel drop.
    for (int dl_attempt = 0; dl_attempt < 3; ++dl_attempt) {
        if (aborted()) {
            return Error::aborted(
                "operator aborted during request-download -- calibration erased, not written, "
                "recoverable: re-run (bootloader and OS intact)");
        }
        DetailedExchange dl_ex = exchange_detailed(download_frame, 0x74U, "request download", 35.0);
        if (dl_ex.result.ok()) {
            break;
        }
        if (dl_ex.result.error().kind == ErrorKind::Aborted ||
            dl_ex.result.error().kind == ErrorKind::DeviceOpen ||
            dl_ex.is_nrc) {
            return std::move(dl_ex.result).error();
        }
        if (dl_attempt == 2) {
            return std::move(dl_ex.result).error();
        }
        say("  request-download got no answer -> channel dropped after erase; reconnecting and "
            "re-authenticating, then re-opening download");
        clock_.sleep_sec(kSettleAfterEraseSec);
        MED9_TRY_DONE(reconnect_and_reauth(ReconnectReason::AfterErase));
    }

    // TransferData (0x36): 8 s per-frame timeout.
    const std::size_t total = payload.size();
    std::size_t sent = 0U;
    for (std::size_t i = 0U; i < nframes; ++i) {
        if (aborted()) {
            const std::string_view state =
                (i == 0U) ? "calibration erased, not written" : "calibration partially written";
            return Error::aborted(
                "operator aborted at transfer frame " + std::to_string(i + 1U) + "/" +
                std::to_string(nframes) + " -- " + std::string{state} +
                ", recoverable: re-run (bootloader and OS intact)");
        }
        cal_stage_ = CalStage::WriteStarted;
        // Drop the leading length byte from transfer_data_frames; TP2.0 frames length.
        const std::span<const std::uint8_t> kwp =
            std::span<const std::uint8_t>{frames.at(i)}.subspan(1U);
        MED9_TRY(
            td_resp,
            exchange(
                kwp,
                0x76U,
                "transfer " + std::to_string(i + 1U) + "/" + std::to_string(nframes),
                kRecvGapToleranceSec));
        (void)td_resp;
        sent += kwp.size() - 1U;
        if (((i + 1U) % 20U) == 0U || (i + 1U) == nframes) {
            const double frac =
                0.10 + 0.78 * (static_cast<double>(sent) / static_cast<double>(total));
            const std::size_t pct = (total > 0U) ? ((sent * 100U) / total) : 100U;
            rp(frac,
               "writing calibration " + std::to_string(pct) + "% (" + std::to_string(sent) +
                   " / " + std::to_string(total) + " bytes)");
        }
    }

    MED9_TRY(exit_resp, exchange(wire::f_transfer_exit(), 0x77U, "transfer exit", 35.0));
    (void)exit_resp;
    rp(1.0, "region flashed");
    return ok();
}

Result<Med9Flasher::VerifyStep> Med9Flasher::verify_region(
    std::uint32_t start,
    std::uint32_t end_excl,
    std::uint16_t cksum16,
    bool authoritative,
    std::string_view label) {
    MED9_TRY(c5_frame, wire::f_checksum(start, end_excl - 1U, cksum16));
    DetailedExchange req_ex = exchange_detailed(c5_frame, 0x71U, label, kChecksumDeadlineSec);
    if (!req_ex.result.ok()) {
        if (authoritative && req_ex.is_nrc) {
            return checksum_request_refused(req_ex.nrc);
        }
        if (authoritative && req_ex.result.error().kind == ErrorKind::Aborted) {
            say("  checksum request stopped by operator abort: the calibration was fully "
                "transferred (every 0x76 block ACKed + offline CRC passed), but the ECU's own "
                "0xC5 verdict was not seen. Treat as written-but-unconfirmed: power-cycle and "
                "check the engine starts and runs.");
            return VerifyStep::NoAnswer;
        }
        if (req_ex.is_nrc) {
            say("  (finalize check " + format_hex6(start) +
                ": 31 C5 not accepted -- non-fatal, nothing is written)");
            return VerifyStep::Answered;
        }
        if (authoritative) {
            say(kC5VerdictNotSeen);
        } else {
            say("  (finalize check " + format_hex6(start) +
                ": 31 C5 not accepted -- non-fatal, nothing is written)");
        }
        return VerifyStep::NoAnswer;
    }

    const Bytes& req_resp = req_ex.result.value();
    if (req_resp.size() < 2U || req_resp.at(1) != 0xC5U) {
        if (authoritative) {
            return Error::protocol(
                "ECU-side checksum FAILED to run: unexpected 0x71 routine ID (" +
                hex_compact(req_resp) +
                ", expected 0xC5) -- the written calibration is NOT verified. Recoverable: "
                "re-run the flash (bootloader and OS intact). Do NOT power-cycle expecting it to run.");
        }
        say("  (finalize check " + format_hex6(start) + ": unexpected 0x71 routine ID " +
            hex_compact(req_resp) + " -- non-fatal, nothing is written)");
        return VerifyStep::Answered;
    }

    DetailedExchange poll_ex = poll_routine_detailed(0xC5U, label, kChecksumDeadlineSec);
    if (poll_ex.result.ok()) {
        const Bytes& result = poll_ex.result.value();
        const std::uint8_t status = (result.size() > 2U) ? result.at(2) : 0xFFU;
        say("  " + std::string{label} + " " + format_hex6(start) + " result = " + hex_compact(result));
        if (status != 0x00U && status != 0x40U) {
            if (authoritative) {
                return Error::protocol(
                    "ECU-side checksum FAILED (33 C5 status " + format_hex2(status) +
                    ", expected 0x00 pass) -- the written calibration did NOT verify on the ECU. "
                    "Recoverable: re-run the flash (bootloader and OS intact). Do NOT power-cycle "
                    "expecting it to run.");
            }
            say("  (finalize check " + format_hex6(start) + ": status " + format_hex2(status) +
                ", not a pass -- programming finalize may not trigger; non-fatal, nothing is written)");
        } else if (authoritative) {
            ecu_checksum_confirmed_ = true;
            say("  ECU-side checksum PASSED (33 C5 status " + format_hex2(status) + ")");
        } else {
            ++finalize_passes_;
        }
        return VerifyStep::Answered;
    }

    if (authoritative && poll_ex.result.error().kind == ErrorKind::Aborted) {
        say("  checksum poll stopped by operator abort: the calibration was fully transferred "
            "(every 0x76 block ACKed + offline CRC passed), but the ECU's own 0xC5 verdict was not "
            "seen. Treat as written-but-unconfirmed: power-cycle and check the engine starts and runs.");
        return VerifyStep::NoAnswer;
    }
    if (authoritative && poll_ex.is_nrc) {
        return checksum_result_refused(poll_ex.nrc);
    }
    if (poll_ex.is_nrc) {
        say("  (finalize check " + format_hex6(start) + ": refused -- non-fatal, nothing is written)");
        return VerifyStep::Answered;
    }
    if (authoritative) {
        say(kC5VerdictNotSeen);
    } else {
        say("  (finalize check " + format_hex6(start) + ": no result -- non-fatal, nothing is written)");
    }
    return VerifyStep::NoAnswer;
}

Result<FlashVerdict> Med9Flasher::flash_cal(PreparedCal&& cal, std::string_view confirm_token) {
    ecu_checksum_confirmed_ = false;
    finalize_passes_ = 0U;
    cal_stage_ = CalStage::Untouched;
    last_nrc_.reset();

    if (cal.image().size() != wire::kBinSize) {
        return Error::invalid_input(
            "Prepared calibration image is empty or invalid (expected " +
            std::to_string(wire::kBinSize) + " bytes, got " +
            std::to_string(cal.image().size()) + " bytes; ECU untouched).");
    }

    // Image validation already passed to construct PreparedCal. Report checksum auto-fix and advisories.
    if (cal.checksums_fixed() == 0U) {
        report_progress(0.02, "image OK: 2 MB, MED9.1 checksums valid");
    } else {
        say("  auto-corrected " + std::to_string(cal.checksums_fixed()) +
            " MED9.1 checksum(s) before flashing (calibration data unchanged -- only integrity "
            "checksum bytes were recomputed)");
        report_progress(0.02, "checksums auto-corrected; image ready to flash");
    }
    for (const std::string& adv : cal.advisories()) {
        say("  WARNING: " + adv);
    }

    // Confirm token gate: refuse any token other than "FLASH" before touching the transport.
    if (confirm_token != wire::kConfirmToken) {
        return Error::not_armed(
            "Flash write refused: confirmation token must be \"FLASH\" (ECU untouched).");
    }

    // Link + voltage presence check on open handle (magnitude never blocks).
    MED9_TRY_DONE(reconnect(ReconnectReason::Initial));

    const VoltageReading voltage = tx_.read_voltage();
    switch (voltage.kind) {
        case VoltageKind::Millivolts:
            if (voltage.millivolts == 0U) {
                return Error::no_voltage(
                    "no voltage on the OBD line -- the ECU is not powered or the cable is not "
                    "connected. Turn the ignition ON, check the cable, and retry.");
            } else {
                char vbuf[64] = {};
                std::snprintf(
                    vbuf,
                    sizeof(vbuf),
                    "  OBD voltage present: %u.%02u V",
                    static_cast<unsigned int>(voltage.millivolts / 1000U),
                    static_cast<unsigned int>((voltage.millivolts % 1000U) / 10U));
                say(vbuf);
            }
            break;
        case VoltageKind::ReadFailed:
            return Error::voltage_read_failed(
                "could not read OBD voltage from the interface (the cable/handle may have dropped) "
                "-- recheck the connection and retry. No erase has occurred; the ECU is untouched. (" +
                voltage.detail + ")");
        case VoltageKind::Unavailable:
            break;
    }

    // Non-destructive ECU ident + advisory PN cross-check + SA2 security access.
    const Bytes ident = read_ecu_ident();
    const std::vector<std::string> ids = proto::ascii_ids(ident);
    if (!ids.empty()) {
        say("  ECU part numbers: " + join_strings(ids, ", "));
    }
    check_identity(cal.image(), ident);
    MED9_TRY(first_key, security_access(false));
    (void)first_key;
    report_progress(0.06, "ECU linked, SA2 security OK");

    if (aborted()) {
        return Error::aborted(
            "operator aborted before entering programming (10 85) -- ECU untouched (no write occurred)");
    }

    // Enter programming session (10 85): stops engine OS, starts programming engine (locked, new channel).
    report_progress(
        0.08,
        "entering programming session (10 85) -- TP2.0 channel will renegotiate (not an ECU reset)");
    DetailedExchange prog_ex =
        exchange_detailed(wire::f_start_programming(), 0x50U, "start programming", 6.0);
    if (!prog_ex.result.ok()) {
        if (prog_ex.result.error().kind == ErrorKind::Aborted ||
            prog_ex.result.error().kind == ErrorKind::DeviceOpen) {
            return std::move(prog_ex.result).error();
        }
        if (prog_ex.is_nrc) {
            return Error::protocol(
                prog_ex.result.error().message +
                " -- the ECU refused to enter programming and stayed in its application; "
                "nothing was erased or written");
        }
        say("  10 85: no reply on the old channel (the ECU moved to its programming engine -- "
            "expected) -- reconnecting");
    }
    clock_.sleep_sec(kSettleAfter1085Sec);

    // Fresh channel + re-ident + mandatory re-authentication (programming engine starts locked).
    report_progress(0.10, "reconnecting + re-authenticating (the programming engine starts locked)");
    MED9_TRY_DONE(reconnect(ReconnectReason::AfterProgramming));
    (void)read_ecu_ident();
    MED9_TRY(prog_key, security_access(false));
    (void)prog_key;

    // Last clean exit before erase.
    if (aborted()) {
        return Error::aborted("operator aborted before erase -- ECU untouched (no write occurred)");
    }

    const std::span<const std::uint8_t> region =
        cal.image().subspan(wire::kCalStart, wire::kCalEnd - wire::kCalStart);
    cal_stage_ = CalStage::Untouched;

    Done write_res = flash_region(wire::kCalStart, wire::kCalEnd, region, 0.12, 0.82);
    if (!write_res.ok()) {
        if (write_res.error().kind == ErrorKind::Aborted) {
            say(cal_stage_abort_narration(cal_stage_));
            return std::move(write_res).error();
        }
        say(cal_stage_failure_narration(cal_stage_));
        return Error::make(
            write_res.error().kind,
            cal_stage_failure_error(cal_stage_, write_res.error().message));
    }

    // Authoritative 31 C5 + 33 C5 (counter 0 -> 1).
    const std::uint16_t cal_ck = proto::region_checksum16(region);
    report_progress(0.86, "verifying calibration on the ECU (31 C5)");
    auto auth_c5 = verify_region(wire::kCalStart, wire::kCalEnd, cal_ck, true, "checksum");
    if (!auth_c5.ok()) {
        say("  calibration checksum did NOT pass on the ECU -- recoverable: re-run the flash "
            "(bootloader and OS intact).");
        return std::move(auth_c5).error();
    }

    // Finalize burst: repeat cal 31 C5 kFinalizeCalRepeat (4) times so counter reaches 4 and triggers
    // the ECU programming-finalize write (EEPROM 0x288=0, clearing "programming not finalized").
    report_progress(0.92, "finalizing programming (repeating calibration 31 C5 check)");
    finalize_passes_ = 0U;
    for (std::size_t rep = 0U; rep < wire::kFinalizeCalRepeat; ++rep) {
        if (aborted()) {
            break;
        }
        auto rep_res = verify_region(wire::kCalStart, wire::kCalEnd, cal_ck, false, "finalize");
        if (!ecu_checksum_confirmed_ && rep_res.ok() && rep_res.value() == VerifyStep::NoAnswer) {
            say("  (finalize: checksum polls go unanswered; skipping remaining repeats)");
            break;
        }
    }
    if (finalize_passes_ < wire::kFinalizeCalRepeat) {
        say("  NOTE: programming finalize saw " + std::to_string(finalize_passes_) + " of " +
            std::to_string(wire::kFinalizeCalRepeat) +
            " passes -- the ECU may still be marked 'programming not finalized'. Start the engine "
            "after a key cycle before trusting this flash.");
    }

    // Session close: StopDiagnosticSession (0x20) + StopCommunication (0x82).
    report_progress(0.95, "calibration written; closing diagnostic session");
    const std::array<std::pair<std::string_view, Bytes>, 2> close_frames = {{
        {"stop session", proto::f_stop_session()},
        {"stop communication", proto::f_stop_communication()},
    }};
    for (const auto& [what, frame] : close_frames) {
        const double t0 = clock_.now_sec();
        const Bytes rx = tx_.send(frame);
        record_frame(what, frame, rx, t0);
    }

    FlashVerdict verdict = FlashVerdict::Confirmed;
    if (!ecu_checksum_confirmed_) {
        verdict = FlashVerdict::ChecksumUnconfirmed;
    } else if (finalize_passes_ < wire::kFinalizeCalRepeat) {
        verdict = FlashVerdict::FinalizeUnconfirmed;
    }

    switch (verdict) {
        case FlashVerdict::Confirmed:
            report_progress(
                1.0,
                "WRITTEN + ECU CHECKSUM PASSED (33 C5). The ECU is still in its programming "
                "session (normal): turn ignition OFF for ~30 s, then ON, then start the engine.");
            break;
        case FlashVerdict::ChecksumUnconfirmed:
            report_progress(
                1.0,
                "WRITTEN, but ECU CHECKSUM NOT CONFIRMED -- every 0x76 block was ACKed and the "
                "offline CRC passed, but the ECU's own 0x31 C5 verdict was not seen. Power-cycle "
                "(ignition OFF ~30 s, ON, START) and verify the engine starts and runs; if not, "
                "re-run the flash (bootloader and OS intact).");
            break;
        case FlashVerdict::FinalizeUnconfirmed:
            report_progress(
                1.0,
                "WRITTEN + ECU CHECKSUM PASSED, but programming finalize was NOT confirmed (" +
                    std::to_string(finalize_passes_) + " of " +
                    std::to_string(wire::kFinalizeCalRepeat) +
                    " repeat checks passed). Power-cycle (ignition OFF ~30 s, ON, START) and "
                    "verify the engine starts and runs; if not, re-run the flash (bootloader and OS intact).");
            break;
    }
    return verdict;
}

Result<FlashVerdict> flash_cal(
    PreparedCal&& cal,
    std::string_view confirm_token,
    Transport& transport,
    Clock& clock,
    CalStage* out_stage,
    FlashCallbacks callbacks) {
    Med9Flasher flasher(transport, clock, std::move(callbacks));
    auto res = flasher.flash_cal(std::move(cal), confirm_token);
    if (out_stage != nullptr) {
        *out_stage = flasher.cal_stage();
    }
    return res;
}

} // namespace med9::flash
