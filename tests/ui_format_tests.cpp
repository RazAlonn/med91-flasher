#include "doctest/doctest.h"

#include "ui/ui_format.hpp"

#include <algorithm>
#include <cctype>
#include <limits>
#include <string>

namespace {

std::string to_lower_copy(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (const char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool contains_ci(std::string_view haystack, std::string_view needle) {
    return to_lower_copy(haystack).find(to_lower_copy(needle)) != std::string::npos;
}

} // namespace

TEST_CASE("ui_format: cable badge, guidance, and progressive picker visibility") {
    med9::LinkSnapshot link;
    link.state = med9::CableState::Searching;
    link.auto_selected = true;
    auto searching_badge = med9::ui::format_cable_badge(link);
    auto searching_guide = med9::ui::format_cable_guidance(link);
    CHECK(searching_badge.tone == med9::ui::Tone::Neutral);
    CHECK(contains_ci(searching_badge.text, "searching"));
    CHECK(searching_guide.tone == med9::ui::Tone::Neutral);
    CHECK(contains_ci(searching_guide.text, "openport"));
    CHECK_FALSE(med9::ui::should_show_cable_picker(link));

    // Connected with 1 cable hides dropdown and hides guidance line.
    link.state = med9::CableState::Connected;
    link.active_id = "usb:1";
    link.active_label = "OpenPort 2.0 (COM4)";
    link.choices = {{"usb:1", "OpenPort 2.0 (COM4)", true}};
    auto conn_badge = med9::ui::format_cable_badge(link);
    auto conn_guide = med9::ui::format_cable_guidance(link);
    CHECK(conn_badge.tone == med9::ui::Tone::Ok);
    CHECK(conn_badge.text == "OpenPort 2.0 (COM4)");
    CHECK(conn_guide.text.empty());
    CHECK_FALSE(med9::ui::should_show_cable_picker(link));

    // 2 cables shows dropdown automatically.
    link.choices.push_back({"usb:2", "OpenPort 2.0 (COM5)", true});
    CHECK(med9::ui::should_show_cable_picker(link));

    // Manual selection keeps picker visible even with <= 1 cable.
    link.choices.resize(1U);
    link.auto_selected = false;
    CHECK(med9::ui::should_show_cable_picker(link));

    // Windows 11 Code 39 DriverBlocked surfaces error badge + guidance.
    med9::LinkSnapshot blocked;
    blocked.state = med9::CableState::DriverBlocked;
    blocked.guidance = "Uninstall legacy openport.sys or install openport-winusb.";
    auto blk_badge = med9::ui::format_cable_badge(blocked);
    auto blk_guide = med9::ui::format_cable_guidance(blocked);
    CHECK(blk_badge.tone == med9::ui::Tone::Error);
    CHECK(contains_ci(blk_badge.text, "blocked"));
    CHECK(blk_guide.tone == med9::ui::Tone::Error);
    CHECK(contains_ci(blk_guide.text, "openport-winusb"));

    // Linux dialout PermissionDenied surfaces error badge + guidance.
    med9::LinkSnapshot perm;
    perm.state = med9::CableState::PermissionDenied;
    perm.guidance = "Add your user to dialout.";
    CHECK(med9::ui::format_cable_badge(perm).tone == med9::ui::Tone::Error);
    CHECK(med9::ui::format_cable_guidance(perm).tone == med9::ui::Tone::Error);
    CHECK(contains_ci(med9::ui::format_cable_guidance(perm).text, "dialout"));

    // Busy cable surfaces warning badge + guidance.
    med9::LinkSnapshot busy;
    busy.state = med9::CableState::Busy;
    CHECK(med9::ui::format_cable_badge(busy).tone == med9::ui::Tone::Warning);
    CHECK(med9::ui::format_cable_guidance(busy).tone == med9::ui::Tone::Warning);
}

TEST_CASE("ui_format: voltage readout and write hint") {
    med9::VoltageSnapshot v;
    v.status = med9::VoltageStatus::Millivolts;
    v.millivolts = 12450;
    auto ok_v = med9::ui::format_voltage(v);
    CHECK(ok_v.text == "12.5 V");
    CHECK(ok_v.tone == med9::ui::Tone::Ok);
    CHECK(med9::ui::format_write_hint(v).tone == med9::ui::Tone::Neutral);

    v.millivolts = 12400;
    CHECK(med9::ui::format_voltage(v).text == "12.4 V");

    v.millivolts = 0;
    auto zero_v = med9::ui::format_voltage(v);
    CHECK(zero_v.text == "No signal");
    CHECK(zero_v.tone == med9::ui::Tone::Error);
    CHECK(med9::ui::format_write_hint(v).tone == med9::ui::Tone::Error);

    v.status = med9::VoltageStatus::Unavailable;
    auto unavail = med9::ui::format_voltage(v);
    CHECK(unavail.text == "\xE2\x80\x94");
    CHECK(unavail.tone == med9::ui::Tone::Neutral);
    CHECK(med9::ui::format_write_hint(v).tone == med9::ui::Tone::Neutral);

    v.status = med9::VoltageStatus::ReadFailed;
    auto failed = med9::ui::format_voltage(v);
    CHECK(failed.text == "Read failed");
    CHECK(failed.tone == med9::ui::Tone::Error);
    CHECK(med9::ui::format_write_hint(v).tone == med9::ui::Tone::Error);
}

TEST_CASE("ui_format: write confirm lists checksum fixes and advisories without third-party branding") {
    med9::ImageCheck chk;
    chk.ok = true;
    chk.ticket_id = 1;
    chk.checksums_fixed = 3;
    chk.advisories = {
        "Non-blank data found in 0x1F0000..0x200000 (outside cal write region).",
        "Cal boot descriptor 0x1C0100..0x1C013F is non-blank.",
    };
    const std::string body = med9::ui::format_write_confirm("stage1.bin", chk);
    CHECK(contains_ci(body, "stage1.bin"));
    CHECK(contains_ci(body, "3 block(s)"));
    CHECK(contains_ci(body, "0x1C0000..0x1F0000"));
    CHECK(contains_ci(body, "non-blocking"));
    CHECK(contains_ci(body, "0x1F0000..0x200000"));
    CHECK(contains_ci(body, "0x1C0100..0x1C013F"));
}

TEST_CASE("ui_format: flash verdict banners are truthful and instruct key cycle") {
    med9::Snapshot snap;
    snap.activity = med9::Activity::Idle;

    snap.last_flash_verdict = med9::FlashVerdict::Confirmed;
    auto confirmed = med9::ui::format_status_banner(snap);
    CHECK(confirmed.tone == med9::ui::Tone::Ok);
    CHECK(contains_ci(confirmed.text, "ignition off"));

    snap.last_flash_verdict = med9::FlashVerdict::ChecksumUnconfirmed;
    auto chk_unconf = med9::ui::format_status_banner(snap);
    CHECK(chk_unconf.tone == med9::ui::Tone::Warning);
    CHECK(contains_ci(chk_unconf.text, "checksum"));
    CHECK(contains_ci(chk_unconf.text, "ignition off"));

    snap.last_flash_verdict = med9::FlashVerdict::FinalizeUnconfirmed;
    auto fin_unconf = med9::ui::format_status_banner(snap);
    CHECK(fin_unconf.tone == med9::ui::Tone::Warning);
    CHECK(contains_ci(fin_unconf.text, "finalization"));

    snap.last_flash_verdict = med9::FlashVerdict::Aborted;
    auto aborted = med9::ui::format_status_banner(snap);
    CHECK(aborted.tone == med9::ui::Tone::Warning);
    CHECK(contains_ci(aborted.text, "aborted"));

    snap.last_flash_verdict = med9::FlashVerdict::Failed;
    snap.last_error = "Link dropped during erase";
    auto failed = med9::ui::format_status_banner(snap);
    CHECK(failed.tone == med9::ui::Tone::Error);
    CHECK(contains_ci(failed.text, "Link dropped during erase"));
}

TEST_CASE("ui_format: filter_measurements, format_measuring_value, and name-only TSV") {
    const std::vector<med9::MeasuringItem> catalog = {
        {115U, 4U, "Boost Pressure (actual)", "", ""},
        {115U, 3U, "Boost Pressure (specified)", "", ""},
        {1U, 2U, "Coolant Temperature (G62)", "", ""},
        {1U, 1U, "Engine Speed (G28)", "", ""},
    };

    CHECK(med9::ui::filter_measurements(catalog, "").size() == 4U);
    CHECK(med9::ui::filter_measurements(catalog, "   ").size() == 4U);

    const auto boost = med9::ui::filter_measurements(catalog, "boost");
    REQUIRE(boost.size() == 2U);
    CHECK(boost[0].name == "Boost Pressure (actual)");
    CHECK(boost[1].name == "Boost Pressure (specified)");

    // Group numbers are not matched; filtering is strictly by measurement name.
    CHECK(med9::ui::filter_measurements(catalog, "115").empty());

    CHECK(med9::ui::format_measuring_value("", "") == "\xE2\x80\x94");
    CHECK(med9::ui::format_measuring_value("760", "/min") == "760 /min");
    CHECK(med9::ui::format_measuring_value("83.0", "\xC2\xB0" "C") == "83.0\xC2\xB0" "C");
    CHECK(med9::ui::format_measuring_value("Enabled", "") == "Enabled");

    const std::vector<med9::MeasuringRow> rows = {
        {1U, 1U, "Engine Speed (G28)", "760", "/min", "Range: 0...6500 RPM"},
        {1U, 2U, "Coolant Temperature (G62)", "83.0", "\xC2\xB0" "C", ""},
    };
    const std::string tsv = med9::ui::format_measuring_tsv(rows);
    CHECK(tsv == "Engine Speed (G28)\t760 /min\nCoolant Temperature (G62)\t83.0\xC2\xB0" "C\n");
    CHECK_FALSE(contains_ci(tsv, "group"));
    CHECK_FALSE(contains_ci(tsv, "field"));
}

TEST_CASE("ui_format: log warning highlight and fault reread warning") {
    std::vector<med9::LogEntry> log = {
        {1.0, med9::LogLevel::Info, "Ready"},
        {2.5, med9::LogLevel::Warning, "Advisory warning"},
    };
    CHECK(med9::ui::has_new_warning_or_error(log, 0));
    CHECK(med9::ui::has_new_warning_or_error(log, 1));
    CHECK_FALSE(med9::ui::has_new_warning_or_error(log, 2));

    const std::string line = med9::ui::format_log_entry(log[1]);
    CHECK(contains_ci(line, "2.50s"));
    CHECK(contains_ci(line, "WARN"));
    CHECK(contains_ci(line, "Advisory warning"));

    med9::Snapshot snap;
    snap.faults_reread_ok = false;
    snap.last_error = "timeout";
    const auto fstat = med9::ui::format_fault_status(snap, true);
    CHECK(fstat.tone == med9::ui::Tone::Warning);
    CHECK(contains_ci(fstat.text, "re-read failed"));
    CHECK(contains_ci(fstat.text, "stale"));
}

TEST_CASE("ui_format: elapsed timer and fault report formatting") {
    CHECK(med9::ui::format_elapsed(0.0, false) == "Elapsed 00:00");
    CHECK(med9::ui::format_elapsed(125.9, false) == "Elapsed 02:05");
    CHECK(med9::ui::format_elapsed(65.0, true) == "Total 01:05");

    med9::EcuIdentity id;
    id.part_number = "1K8907115F";
    id.vw_sw = "0040";
    id.system_name = "2.0l R4/4V TFSI";
    std::vector<med9::FaultEntry> faults = {
        {0x0130, 0x24, "P0130", "00304", "00100100", "O2 Sensor Circuit"},
    };
    med9::FreezeFrameSnapshot ff;
    ff.available = true;
    ff.dtc_code = 0x0130;
    ff.lines = {"Freeze Frame:", "    RPM: 800 /min"};

    const std::string report = med9::ui::format_fault_report(faults, ff, id, true);
    CHECK(contains_ci(report, "1K8907115F"));
    CHECK(contains_ci(report, "P0130"));
    CHECK(contains_ci(report, "00304"));
    CHECK(contains_ci(report, "O2 Sensor Circuit"));
    CHECK(contains_ci(report, "RPM: 800 /min"));
}

TEST_CASE("ui_format: stale Confirmed verdict never masks last_error") {
    med9::Snapshot snap;
    snap.activity = med9::Activity::Idle;
    snap.last_flash_verdict = med9::FlashVerdict::Confirmed;
    snap.last_error = "OpenPort 2.0 cable disconnected";
    snap.status_text = snap.last_error;

    const auto banner = med9::ui::format_status_banner(snap);
    CHECK(banner.tone == med9::ui::Tone::Error);
    CHECK(contains_ci(banner.text, "cable disconnected"));

    // Benign confirmation status_text must never hide last_error.
    snap.status_text = "Calibration write confirmed by ECU.";
    const auto banner_with_benign_status = med9::ui::format_status_banner(snap);
    CHECK(banner_with_benign_status.tone == med9::ui::Tone::Error);
    CHECK(banner_with_benign_status.text == snap.last_error);

    // Even when status_text is empty, last_error still surfaces as an error.
    snap.status_text.clear();
    const auto banner_no_status = med9::ui::format_status_banner(snap);
    CHECK(banner_no_status.tone == med9::ui::Tone::Error);
    CHECK(contains_ci(banner_no_status.text, "cable disconnected"));
}

TEST_CASE("ui_format: idle error banner prefers last_error over benign status_text") {
    med9::Snapshot snap;
    snap.activity = med9::Activity::Idle;
    snap.last_flash_verdict = med9::FlashVerdict::None;
    snap.status_text = "Live data stopped.";
    snap.last_error = "Unable to create diagnostic CSV file: log.csv";

    const auto banner = med9::ui::format_status_banner(snap);
    CHECK(banner.tone == med9::ui::Tone::Error);
    CHECK(banner.text == snap.last_error);
}

TEST_CASE("ui_format: extreme voltage, elapsed time, and log timestamp edge cases") {
    // 32-bit unsigned overflow sentinel in millivolts must not wrap to "0.0 V".
    med9::VoltageSnapshot v;
    v.status = med9::VoltageStatus::Millivolts;
    v.millivolts = 0xFFFFFFFFU;
    const auto max_v = med9::ui::format_voltage(v);
    CHECK(max_v.text == "4294967.3 V");
    CHECK(max_v.tone == med9::ui::Tone::Ok);

    v.millivolts = 0xFFFFFFFFU - 49U;
    CHECK(med9::ui::format_voltage(v).text == "4294967.2 V");

    // Huge finite elapsed durations clamp safely without float-to-uint64 UB.
    const std::string at_cap = med9::ui::format_elapsed(1.0e18, false);
    CHECK(at_cap == "Elapsed 16666666666666666:40");
    CHECK(med9::ui::format_elapsed(1.0e20, false) == at_cap);
    CHECK(med9::ui::format_elapsed(std::numeric_limits<double>::max(), false) == at_cap);
    CHECK(med9::ui::format_elapsed(std::numeric_limits<double>::quiet_NaN(), false) == "Elapsed 00:00");
    CHECK(med9::ui::format_elapsed(-5.0, true) == "Total 00:00");

    // Negative zero normalizes to positive zero; huge timestamps preserve the severity tag.
    const med9::LogEntry neg_zero{-0.0, med9::LogLevel::Info, "started"};
    const std::string neg_zero_line = med9::ui::format_log_entry(neg_zero);
    CHECK(neg_zero_line == "[   0.00s] [INFO] started");

    const med9::LogEntry huge_ts{1.0e30, med9::LogLevel::Error, "link lost"};
    const std::string huge_line = med9::ui::format_log_entry(huge_ts);
    CHECK(huge_line.find("[ERR ] link lost") != std::string::npos);
    CHECK(huge_line.front() == '[');
}
