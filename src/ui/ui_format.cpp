#include "ui_format.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <limits>
#include <sstream>

namespace med9::ui {
namespace {

std::string trim_ascii(std::string_view s) {
    std::size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])) != 0) {
        ++start;
    }
    std::size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])) != 0) {
        --end;
    }
    return std::string{s.substr(start, end - start)};
}

std::size_t find_ci(std::string_view haystack, std::string_view needle) {
    if (needle.empty() || needle.size() > haystack.size()) {
        return std::string_view::npos;
    }
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            const auto a = static_cast<unsigned char>(haystack[i + j]);
            const auto b = static_cast<unsigned char>(needle[j]);
            if (std::tolower(a) != std::tolower(b)) {
                match = false;
                break;
            }
        }
        if (match) {
            return i;
        }
    }
    return std::string_view::npos;
}

const char* log_level_tag(LogLevel level) {
    switch (level) {
    case LogLevel::Info:
        return "INFO";
    case LogLevel::Warning:
        return "WARN";
    case LogLevel::Error:
        return "ERR ";
    }
    return "INFO";
}

} // namespace

StyledText format_cable_badge(const LinkSnapshot& link) {
    switch (link.state) {
    case CableState::Connected:
        return {
            !link.active_label.empty() ? link.active_label : std::string{"OpenPort 2.0 connected"},
            Tone::Ok,
        };
    case CableState::Searching:
        return {
            !link.auto_selected ? std::string{"Selected cable disconnected"}
                                : std::string{"Searching for OpenPort 2.0..."},
            Tone::Neutral,
        };
    case CableState::DriverBlocked:
        return {"OpenPort 2.0 driver blocked", Tone::Error};
    case CableState::PermissionDenied:
        return {"OpenPort 2.0 permission denied", Tone::Error};
    case CableState::Busy:
        return {"OpenPort 2.0 in use", Tone::Warning};
    }
    return {"Searching for OpenPort 2.0...", Tone::Neutral};
}

StyledText format_cable_guidance(const LinkSnapshot& link) {
    switch (link.state) {
    case CableState::Connected:
        return {"", Tone::Neutral};
    case CableState::Searching:
        return {
            !link.guidance.empty() ? link.guidance
                                   : std::string{"Connect an OpenPort 2.0 cable over USB."},
            Tone::Neutral,
        };
    case CableState::DriverBlocked:
        return {
            !link.guidance.empty()
                ? link.guidance
                : std::string{
                      "Windows blocked openport.sys (Code 39). Uninstall the legacy Tactrix driver "
                      "to use inbox USB serial, or install openport-winusb."},
            Tone::Error,
        };
    case CableState::PermissionDenied:
        return {
            !link.guidance.empty()
                ? link.guidance
                : std::string{
                      "Permission denied for the OpenPort 2.0 serial device. Add your user to "
                      "dialout or install a udev rule for USB 0403:cc4d."},
            Tone::Error,
        };
    case CableState::Busy:
        return {
            !link.guidance.empty()
                ? link.guidance
                : std::string{"Close any other application using the OpenPort 2.0 cable."},
            Tone::Warning,
        };
    }
    return {"", Tone::Neutral};
}

bool should_show_cable_picker(const LinkSnapshot& link) noexcept {
    return link.choices.size() > 1U || !link.auto_selected;
}

StyledText format_voltage(const VoltageSnapshot& voltage) {
    switch (voltage.status) {
    case VoltageStatus::Millivolts: {
        if (voltage.millivolts == 0) {
            return {"No signal", Tone::Error};
        }
        const std::uint64_t tenths =
            (static_cast<std::uint64_t>(voltage.millivolts) + 50ULL) / 100ULL;
        const std::uint64_t whole = tenths / 10ULL;
        const std::uint64_t frac = tenths % 10ULL;
        return {std::to_string(whole) + "." + std::to_string(frac) + " V", Tone::Ok};
    }
    case VoltageStatus::Unavailable:
        return {"\xE2\x80\x94", Tone::Neutral};
    case VoltageStatus::ReadFailed:
        return {"Read failed", Tone::Error};
    }
    return {"\xE2\x80\x94", Tone::Neutral};
}

StyledText format_write_hint(const VoltageSnapshot& voltage) {
    switch (voltage.status) {
    case VoltageStatus::Millivolts:
        if (voltage.millivolts == 0) {
            return {
                "No OBD power detected — connect cable to a powered ECU to enable Write.",
                Tone::Error,
            };
        }
        break;
    case VoltageStatus::ReadFailed:
        return {
            "Voltage read failed — check the OpenPort 2.0 cable connection and retry.",
            Tone::Error,
        };
    case VoltageStatus::Unavailable:
        break;
    }
    return {
        "Keep the battery on a charger during Write. Checksums are corrected automatically.",
        Tone::Neutral,
    };
}

std::string display_or_dash(std::string_view text) {
    const std::string trimmed = trim_ascii(text);
    return trimmed.empty() ? std::string{"\xE2\x80\x94"} : trimmed;
}

std::string format_elapsed(double seconds, bool finished) {
    constexpr double kMaxElapsedSec = 1.0e18;
    double clamped = 0.0;
    if (std::isfinite(seconds) && seconds > 0.0) {
        clamped = std::min(seconds, kMaxElapsedSec);
    }
    const auto total_sec = static_cast<unsigned long long>(std::floor(clamped));
    const unsigned long long mins = total_sec / 60ULL;
    const unsigned long long secs = total_sec % 60ULL;
    std::array<char, 48> buf{};
    std::snprintf(
        buf.data(),
        buf.size(),
        "%s %02llu:%02llu",
        finished ? "Total" : "Elapsed",
        mins,
        secs);
    return std::string{buf.data()};
}

std::string format_write_confirm(std::string_view filename, const ImageCheck& check) {
    std::ostringstream out;
    out << "Write calibration to the ECU?\n\n";
    out << "File: " << (filename.empty() ? "(unnamed)" : filename) << "\n";
    out << "Region: Calibration only (0x1C0000..0x1F0000, 192 KB). Bootloader and OS are untouched.\n";
    if (check.checksums_fixed == 0) {
        out << "Checksums: valid (0 corrections needed).\n";
    } else {
        out << "Checksums: " << check.checksums_fixed
            << " block(s) will be auto-corrected before writing.\n";
    }
    if (!check.advisories.empty()) {
        out << "\nAdvisories (non-blocking):\n";
        for (const auto& note : check.advisories) {
            out << "  - " << note << "\n";
        }
    }
    out << "\nKeep the battery on a charger and do not turn off ignition or unplug the cable during the write.";
    return out.str();
}

StyledText format_status_banner(const Snapshot& snap) {
    if (snap.activity == Activity::Idle && snap.last_flash_verdict != FlashVerdict::None) {
        switch (snap.last_flash_verdict) {
        case FlashVerdict::Confirmed:
            if (!snap.last_error.empty()) {
                break;
            }
            return {
                "Calibration written and confirmed. Turn ignition OFF for 10 seconds, then turn ON to start.",
                Tone::Ok,
            };
        case FlashVerdict::ChecksumUnconfirmed: {
            std::string msg =
                "Calibration written, but ECU checksum verification was not confirmed. "
                "Turn ignition OFF for 10 seconds and verify before driving.";
            if (!snap.last_error.empty()) {
                msg += " (" + snap.last_error + ")";
            }
            return {msg, Tone::Warning};
        }
        case FlashVerdict::FinalizeUnconfirmed: {
            std::string msg =
                "Calibration written, but finalization reply was not confirmed. "
                "Turn ignition OFF for 10 seconds and verify before driving.";
            if (!snap.last_error.empty()) {
                msg += " (" + snap.last_error + ")";
            }
            return {msg, Tone::Warning};
        }
        case FlashVerdict::Aborted: {
            std::string msg = "Write aborted";
            if (!snap.last_error.empty()) {
                msg += ": " + snap.last_error;
            } else {
                msg += " at frame boundary. Calibration-only writes are recoverable — re-run Write to finish.";
            }
            return {msg, Tone::Warning};
        }
        case FlashVerdict::Failed: {
            std::string msg = "Write failed";
            if (!snap.last_error.empty()) {
                msg += ": " + snap.last_error;
            }
            return {msg, Tone::Error};
        }
        case FlashVerdict::None:
            break;
        }
    }

    if (snap.activity == Activity::Idle && !snap.last_error.empty()) {
        return {snap.last_error, Tone::Error};
    }

    if (!snap.status_text.empty()) {
        return {snap.status_text, Tone::Neutral};
    }

    return {
        "Ready. Click Identify to check the ECU link, or Write to select a 2 MB calibration file.",
        Tone::Neutral,
    };
}

std::string format_log_entry(const LogEntry& entry) {
    const double ts = (std::isfinite(entry.timestamp_sec) && entry.timestamp_sec > 0.0)
        ? entry.timestamp_sec
        : 0.0;
    const char* tag = log_level_tag(entry.level);
    std::array<char, 40> stack_buf{};
    const int needed = std::snprintf(stack_buf.data(), stack_buf.size(), "[%7.2fs] [%s] ", ts, tag);
    if (needed < 0) {
        return std::string{"[   0.00s] ["} + tag + "] " + entry.text;
    }
    const auto prefix_len = static_cast<std::size_t>(needed);
    if (prefix_len < stack_buf.size()) {
        std::string out;
        out.reserve(prefix_len + entry.text.size());
        out.append(stack_buf.data(), prefix_len);
        out.append(entry.text);
        return out;
    }
    std::string out(prefix_len + 1U, '\0');
    (void)std::snprintf(out.data(), out.size(), "[%7.2fs] [%s] ", ts, tag);
    out.resize(prefix_len);
    out.append(entry.text);
    return out;
}

bool has_new_warning_or_error(const std::vector<LogEntry>& log, std::size_t seen_count) {
    if (seen_count >= log.size()) {
        return false;
    }
    for (std::size_t i = seen_count; i < log.size(); ++i) {
        if (log[i].level == LogLevel::Warning || log[i].level == LogLevel::Error) {
            return true;
        }
    }
    return false;
}

std::vector<MeasuringItem> filter_measurements(
    const std::vector<MeasuringItem>& available,
    std::string_view query) {
    const std::string q = trim_ascii(query);
    if (q.empty()) {
        return available;
    }
    std::vector<MeasuringItem> hits;
    hits.reserve(available.size());
    for (const auto& item : available) {
        if (find_ci(item.name, q) != std::string_view::npos) {
            hits.push_back(item);
        }
    }
    return hits;
}

std::string format_measuring_value(std::string_view value_text, std::string_view unit) {
    const std::string val = trim_ascii(value_text);
    if (val.empty()) {
        return std::string{"\xE2\x80\x94"};
    }
    const std::string u = trim_ascii(unit);
    if (u.empty()) {
        return val;
    }
    // Degree units (°C, °, °KW) attach directly without a space.
    if (u.size() >= 2U &&
        static_cast<unsigned char>(u[0]) == 0xC2U &&
        static_cast<unsigned char>(u[1]) == 0xB0U) {
        return val + u;
    }
    return val + " " + u;
}

std::string format_measuring_tsv(const std::vector<MeasuringRow>& rows) {
    std::ostringstream out;
    for (const auto& r : rows) {
        out << display_or_dash(r.name) << '\t'
            << format_measuring_value(r.value_text, r.unit) << '\n';
    }
    return out.str();
}

StyledText format_fault_status(const Snapshot& snap, bool has_read) {
    if (snap.activity == Activity::ReadingFaults) {
        return {"Reading fault codes...", Tone::Neutral};
    }
    if (snap.activity == Activity::ReadingFreezeFrame) {
        return {"Reading freeze frame...", Tone::Neutral};
    }
    if (snap.activity == Activity::ClearingFaults) {
        return {"Clearing fault codes and re-reading...", Tone::Neutral};
    }
    if (!snap.faults_reread_ok) {
        std::string msg =
            "Fault codes were cleared, but the immediate re-read failed — displayed list may be stale. "
            "Click Read Codes to verify.";
        if (!snap.last_error.empty()) {
            msg += " (" + snap.last_error + ")";
        }
        return {msg, Tone::Warning};
    }
    if (!snap.last_error.empty() && snap.activity == Activity::Idle) {
        return {snap.last_error, Tone::Error};
    }
    if (!has_read) {
        return {"Click Read Codes to scan the ECU for stored fault codes.", Tone::Neutral};
    }
    if (snap.faults.empty()) {
        return {"No fault codes found — ECU fault memory is clean.", Tone::Ok};
    }
    return {std::to_string(snap.faults.size()) + " fault code(s) stored.", Tone::Warning};
}

std::string format_fault_report(
    const std::vector<FaultEntry>& faults,
    const FreezeFrameSnapshot& freeze,
    const EcuIdentity& identity,
    bool has_identity) {
    std::ostringstream out;
    out << "MED9.1 Fault Codes Report\n";
    if (has_identity) {
        out << "Part Number: " << display_or_dash(identity.part_number)
            << " | VW SW: " << display_or_dash(identity.vw_sw)
            << " | System: " << display_or_dash(identity.system_name) << "\n";
    }
    if (faults.empty()) {
        out << "No fault codes found.\n";
        return out.str();
    }
    out << faults.size() << " fault code(s) found:\n\n";
    for (const auto& f : faults) {
        out << f.sae_code;
        if (!f.vag_code.empty()) {
            out << " (" << f.vag_code << ")";
        }
        if (!f.description.empty()) {
            out << " - " << f.description;
        }
        out << "\n";
        if (!f.status_bits.empty()) {
            out << "    Status: " << f.status_bits << "\n";
        }
        if (freeze.available && freeze.dtc_code == f.code && !freeze.lines.empty()) {
            for (const auto& line : freeze.lines) {
                out << "    " << line << "\n";
            }
        }
        out << "\n";
    }
    return out.str();
}

} // namespace med9::ui
