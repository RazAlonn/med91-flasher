#include "diag.hpp"
#include "engine.hpp"
#include "faults.hpp"
#include "flasher.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <type_traits>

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
    CHECK(snap.gates.can_identify);
    CHECK(snap.gates.can_write);
    CHECK(snap.gates.can_measure);
    CHECK(snap.gates.can_faults);
    CHECK(!snap.gates.can_abort);
    CHECK(snap.gates.can_change_driver);

    engine.abort();
    const med9::ImageCheck check = engine.prepare_cal("missing.bin");
    CHECK(!check.ok);
}
