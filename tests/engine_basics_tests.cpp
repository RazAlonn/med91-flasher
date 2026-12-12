#include "diag.hpp"
#include "engine.hpp"
#include "engine/private/engine_mapping.hpp"
#include "faults.hpp"
#include "flasher.hpp"
#include "link.hpp"

#include <doctest/doctest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <type_traits>
#include <vector>

// PreparedCal is move-only with a private constructor so only prepare_cal() can create one.
static_assert(!std::is_default_constructible_v<med9::flash::PreparedCal>);
static_assert(!std::is_copy_constructible_v<med9::flash::PreparedCal>);
static_assert(!std::is_copy_assignable_v<med9::flash::PreparedCal>);
static_assert(std::is_move_constructible_v<med9::flash::PreparedCal>);
static_assert(std::is_move_assignable_v<med9::flash::PreparedCal>);

TEST_CASE("Diag catalog directory verifier accepts staged data/ folder") {
    const std::filesystem::path data_dir{MED9_SOURCE_DIR "/data"};
    const auto count = med9::diag::verify_catalog_dir(data_dir);
    REQUIRE(count.ok());
    CHECK(count.value() == 4U);

    const auto missing = med9::diag::verify_catalog_dir(data_dir / "nonexistent_subdir");
    REQUIRE(!missing.ok());
    CHECK(missing.error().kind == med9::ErrorKind::Io);
}

TEST_CASE("Engine starts Idle with safe UiGates") {
    med9::EngineConfig cfg;
    cfg.data_dir = MED9_SOURCE_DIR "/data";
    med9::Engine engine(cfg);

    const med9::Snapshot snap = engine.snapshot();
    CHECK(snap.activity == med9::Activity::Idle);
    CHECK(snap.link.state == med9::CableState::Searching);
    CHECK(snap.link.auto_selected);
    CHECK(snap.gates.can_identify);
    CHECK(snap.gates.can_write);
    CHECK(snap.gates.can_measure);
    CHECK(snap.gates.can_faults);
    CHECK(!snap.gates.can_abort);
    CHECK(snap.gates.can_change_cable);

    engine.abort();
    const med9::ImageCheck check = engine.prepare_cal("missing.bin");
    CHECK(!check.ok);
}

TEST_CASE("UTF-8 path helpers reject invalid sequences and never throw") {
    const auto valid = med9::engine_private::path_from_utf8("tune_sample.bin");
    REQUIRE(valid.ok());
    CHECK(med9::engine_private::path_to_utf8(valid.value()) == "tune_sample.bin");

    // Non-ASCII valid UTF-8 round-trips cleanly.
    const std::string valid_utf8 = "dir_Jos\xC3\xA9_\xD0\x94/file.bin";
    const auto valid_multi = med9::engine_private::path_from_utf8(valid_utf8);
    REQUIRE(valid_multi.ok());
    CHECK(med9::engine_private::path_to_utf8(valid_multi.value()) == valid_utf8);

    // Malformed UTF-8 sequences return InvalidInput rather than throwing.
    const auto bad_lead = med9::engine_private::path_from_utf8("\xFF\xFE/bad.bin");
    CHECK(!bad_lead.ok());
    CHECK(bad_lead.error().kind == med9::ErrorKind::InvalidInput);

    const auto overlong = med9::engine_private::path_from_utf8("\xC0\xAF/overlong.bin");
    CHECK(!overlong.ok());
    CHECK(overlong.error().kind == med9::ErrorKind::InvalidInput);

    const auto surrogate_utf8 = med9::engine_private::path_from_utf8("\xED\xA0\x80/surrogate.bin");
    CHECK(!surrogate_utf8.ok());
    CHECK(surrogate_utf8.error().kind == med9::ErrorKind::InvalidInput);

    const std::string with_nul = std::string("abc") + '\0' + "def.bin";
    const auto nul_path = med9::engine_private::path_from_utf8(with_nul);
    CHECK(!nul_path.ok());
    CHECK(nul_path.error().kind == med9::ErrorKind::InvalidInput);

#ifdef _WIN32
    // Unpaired UTF-16 surrogate on Windows must not throw out of path_to_utf8 or read_exact_2mb_file.
    std::wstring bad_wide = L"nonexistent_";
    bad_wide.push_back(static_cast<wchar_t>(0xD800U));
    bad_wide.append(L".bin");
    const std::filesystem::path bad_native_path(bad_wide);
    const std::string formatted = med9::engine_private::path_to_utf8(bad_native_path);
    CHECK(!formatted.empty());

    const auto io_res = med9::engine_private::read_exact_2mb_file(bad_native_path);
    CHECK(!io_res.ok());
    CHECK(io_res.error().kind == med9::ErrorKind::Io);
#endif

    // Engine constructor tolerates an invalid UTF-8 data_dir without throwing.
    med9::EngineConfig bad_cfg;
    bad_cfg.data_dir = "\xFF\xFE/bad_catalog_dir";
    med9::Engine engine(bad_cfg);
    const med9::Snapshot snap = engine.snapshot();
    CHECK(snap.activity == med9::Activity::Idle);
    CHECK(!snap.log.empty());
}

TEST_CASE("capture_frame_record safely clamps oversized duration formatting") {
    med9::flash::FrameRecord rec;
    rec.what = "oversized_duration";
    rec.tx = {0x1AU, 0x9BU};
    rec.rx = {0x5AU, 0x9BU};
    rec.nrc = 0x78U;
    rec.ms = 1e40;
    CHECK_NOTHROW(med9::engine_private::capture_frame_record(rec));
}

TEST_CASE("derive_poll_groups filters out-of-range IDs and deduplicates in both modes") {
    med9::CmdStartMeasuring raw_invalid;
    raw_invalid.groups = {0U, 255U};
    CHECK(med9::engine_private::derive_poll_groups(raw_invalid).empty());

    med9::CmdStartMeasuring raw_mixed;
    raw_mixed.groups = {0U, 2U, 1U, 2U, 255U, 1U, 254U};
    const auto raw_out = med9::engine_private::derive_poll_groups(raw_mixed);
    CHECK(raw_out == std::vector<std::uint8_t>{2U, 1U, 254U});

    med9::CmdStartMeasuring watched;
    watched.items = {
        med9::MeasuringItem{0U, 1U, "Invalid0", "", ""},
        med9::MeasuringItem{3U, 1U, "G3", "", ""},
        med9::MeasuringItem{3U, 2U, "G3b", "", ""},
        med9::MeasuringItem{255U, 1U, "Invalid255", "", ""},
        med9::MeasuringItem{1U, 1U, "G1", "", ""},
    };
    const auto watched_out = med9::engine_private::derive_poll_groups(watched);
    CHECK(watched_out == std::vector<std::uint8_t>{3U, 1U});
}

TEST_CASE("decode_ecu_identity collapses whitespace before run comparison and clears placeholder vw_sw") {
    // 1. Space-padded trailing field longer than component descriptor must not wipe system_name.
    {
        const std::string head = "1K8907115F  0030";
        const std::string comp = "2.0l R4/4V TFSI";
        med9::Bytes lid9b;
        lid9b.insert(lid9b.end(), head.begin(), head.end());
        lid9b.push_back(0x00U);
        lid9b.push_back(0x00U);
        lid9b.insert(lid9b.end(), comp.begin(), comp.end());
        lid9b.push_back(0x00U);
        lid9b.push_back(0x00U);
        lid9b.insert(lid9b.end(), 20U, static_cast<std::uint8_t>(' '));

        const std::vector<med9::flash::IdentLid> lids = {
            med9::flash::IdentLid{0x9BU, lid9b},
        };
        const med9::EcuIdentity id = med9::engine_private::decode_ecu_identity(lids, {});
        CHECK(id.part_number == "1K8907115F");
        CHECK(id.vw_sw == "1K8 907 115 F");
        CHECK(id.system_name == "2.0l R4/4V TFSI     0030");
    }

    // 2. Placeholder first token in 0x9B allows raw_ident fallback to populate both part_number and vw_sw.
    {
        const std::string body = "---         0030";
        const std::vector<med9::flash::IdentLid> lids = {
            med9::flash::IdentLid{0x9BU, med9::Bytes(body.begin(), body.end())},
        };
        const std::string raw_text = "1K0907115J";
        const med9::Bytes raw_ident(raw_text.begin(), raw_text.end());
        const med9::EcuIdentity id = med9::engine_private::decode_ecu_identity(lids, raw_ident);
        CHECK(id.part_number == "1K0907115J");
        CHECK(id.vw_sw == "1K0 907 115 J");
    }

    // 3. Placeholder 0x9B with no raw_ident fallback leaves both part_number and vw_sw empty.
    {
        const std::string body = "---";
        const std::vector<med9::flash::IdentLid> lids = {
            med9::flash::IdentLid{0x9BU, med9::Bytes(body.begin(), body.end())},
        };
        const med9::EcuIdentity id = med9::engine_private::decode_ecu_identity(lids, {});
        CHECK(id.part_number.empty());
        CHECK(id.vw_sw.empty());
    }
}

TEST_CASE("build_watched_measuring_rows preserves resolved default name on missed samples") {
    const std::vector<med9::MeasuringItem> items = {
        med9::MeasuringItem{1U, 1U, "", "", ""},
    };
    med9::diag::MeasuringField rpm_field;
    rpm_field.raw_type = 0x01U;
    rpm_field.value = 800.0;
    rpm_field.unit = "/min";
    rpm_field.known = true;

    const std::vector<med9::diag::MeasuringGroup> first_sample = {
        med9::diag::MeasuringGroup{1U, {rpm_field}},
    };
    const auto first_rows =
        med9::engine_private::build_watched_measuring_rows(items, first_sample, {}, nullptr);
    REQUIRE(first_rows.size() == 1U);
    CHECK(first_rows.at(0U).name == "RPM");
    CHECK(!first_rows.at(0U).value_text.empty());

    const std::vector<med9::diag::MeasuringGroup> empty_sample;
    const auto missed_rows =
        med9::engine_private::build_watched_measuring_rows(items, empty_sample, first_rows, nullptr);
    REQUIRE(missed_rows.size() == 1U);
    CHECK(missed_rows.at(0U).name == "RPM");
    CHECK(missed_rows.at(0U).value_text == first_rows.at(0U).value_text);
    CHECK(missed_rows.at(0U).unit == first_rows.at(0U).unit);
}

TEST_CASE("to_link_snapshot propagates preferred_id") {
    med9::LinkStatus status;
    status.health = med9::LinkHealth::Searching;
    status.auto_selected = false;
    status.preferred_id = "cable-b";

    const med9::LinkSnapshot snap = med9::engine_private::to_link_snapshot(status);
    CHECK(snap.state == med9::CableState::Searching);
    CHECK(!snap.auto_selected);
    CHECK(snap.preferred_id == "cable-b");
}
