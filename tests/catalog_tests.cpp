#include "catalog.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

using namespace med9::diag;

namespace {

struct TempDir {
    std::filesystem::path path;

    explicit TempDir(const char* name) {
        path = std::filesystem::temp_directory_path() / name;
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
        std::filesystem::create_directories(path, ec);
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    void write(const char* filename, const char* content) const {
        std::ofstream out(path / filename, std::ios::binary);
        out << content;
    }
};

void write_minimal_valid_catalog(const TempDir& dir) {
    dir.write("ecu_map.json", R"({"1K8907115F": "cdl", "8E0910115???": "axx"})");
    dir.write(
        "measuring_axx.json",
        R"json([{"group":1,"field":0,"name":"General","unit":"","spec":""},)json"
        R"json({"group":1,"field":1,"name":"Engine Speed (G28)","unit":"","spec":"640...840 RPM"}])json");
    dir.write(
        "measuring_cdl.json",
        R"json([{"group":1,"field":0,"name":"General","unit":"","spec":""},)json"
        R"json({"group":1,"field":1,"name":"Engine Speed (G28)","unit":"","spec":"640...800 RPM"}])json");
    dir.write("fault_codes.json", R"json({"90103": "Enabled", "100256": "Mass Air Flow Sensor (G70)"})json");
}

} // namespace

TEST_CASE("DiagCatalog loads staged data/*.json and resolves part numbers, labels, status, and faults") {
    const auto res = DiagCatalog::load(std::filesystem::path{MED9_SOURCE_DIR "/data"});
    REQUIRE(res.ok());
    const DiagCatalog& cat = res.value();

    CHECK(cat.ecu_map_size() == 129U);
    CHECK(cat.measuring_entry_count(EngineFamily::Axx) == 467U);
    CHECK(cat.measuring_entry_count(EngineFamily::Cdl) == 454U);
    CHECK(cat.fault_code_count() == 22045U);

    // Exact match + normalization (spaces, dashes, lowercase) for target vehicle 1K8907115F:
    CHECK(cat.engine_family("1K8907115F") == std::optional<EngineFamily>{EngineFamily::Cdl});
    CHECK(cat.engine_family("1k8-907-115-f") == std::optional<EngineFamily>{EngineFamily::Cdl});
    CHECK(cat.engine_family("1K8 907 115 F") == std::optional<EngineFamily>{EngineFamily::Cdl});
    CHECK(cat.engine_family("1K0907115F") == std::optional<EngineFamily>{EngineFamily::Axx});

    // Wildcard '?' patterns in ecu_map.json (8E0910115??? -> axx):
    CHECK(cat.engine_family("8E0910115") == std::optional<EngineFamily>{EngineFamily::Axx});
    CHECK(cat.engine_family("8E0-910-115-B") == std::optional<EngineFamily>{EngineFamily::Axx});
    CHECK(cat.engine_family("8E0910115AA") == std::optional<EngineFamily>{EngineFamily::Axx});
    CHECK(!cat.engine_family("8E0910115ABCD").has_value());
    CHECK(!cat.engine_family("UNKNOWN999").has_value());

    // Measuring labels:
    CHECK(cat.group_title(EngineFamily::Cdl, 1U) == "General");
    const auto g1f1 = cat.measuring_label(EngineFamily::Cdl, 1U, 1U);
    REQUIRE(g1f1.has_value());
    CHECK(g1f1->name == "Engine Speed (G28)");
    CHECK(!g1f1->spec.empty());
    CHECK(cat.groups(EngineFamily::Cdl).size() == 102U);
    CHECK(cat.groups(EngineFamily::Axx).size() == 101U);

    // Deduplicated alphabetical named measurements:
    const auto cdl_named = cat.unique_named_measurements(EngineFamily::Cdl);
    CHECK(cdl_named.size() == 207U);
    const auto axx_named = cat.unique_named_measurements(EngineFamily::Axx);
    CHECK(axx_named.size() == 223U);
    const auto rpm_it = std::find_if(cdl_named.begin(), cdl_named.end(), [](const MeasuringLabel& m) {
        return m.name == "Engine Speed (G28)";
    });
    REQUIRE(rpm_it != cdl_named.end());
    CHECK(rpm_it->group == 1U);
    CHECK(rpm_it->field == 1U);

    // Status strings (+90000) and fault descriptions (+100000):
    CHECK(cat.measuring_status(103U) == std::optional<std::string_view>{"Enabled"});
    CHECK(cat.measuring_status(104U) == std::optional<std::string_view>{"Disabled"});
    CHECK(!cat.measuring_status(10000U).has_value());
    CHECK(!cat.measuring_status(10001U).has_value());
    CHECK(!cat.measuring_status(0xFFFFU).has_value());
    CHECK(cat.fault_description(0x0001U).has_value());
    CHECK(cat.fault_description(0x0100U).has_value());
    CHECK(cat.fault_description(0x3019U).has_value());
    CHECK(engine_family_name(EngineFamily::Axx) == "axx");
    CHECK(engine_family_name(EngineFamily::Cdl) == "cdl");
}

TEST_CASE("normalize_part_number strips ASCII control characters and separators") {
    const std::string nul_padded = std::string("1k8-907_115 f") + std::string("\0\x01\x1F\v\f\x7F", 6U);
    CHECK(normalize_part_number(nul_padded) == "1K8907115F");

    const auto res = DiagCatalog::load(std::filesystem::path{MED9_SOURCE_DIR "/data"});
    REQUIRE(res.ok());
    CHECK(res.value().engine_family(nul_padded) == std::optional<EngineFamily>{EngineFamily::Cdl});
}

#ifdef _WIN32
TEST_CASE("DiagCatalog::load returns ErrorKind::Io on OS byte-range read failures") {
    auto lock_range = [](const std::filesystem::path& file, DWORD offset, DWORD len) -> HANDLE {
        const std::wstring wpath = file.wstring();
        HANDLE h = CreateFileW(
            wpath.c_str(),
            GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return INVALID_HANDLE_VALUE;
        }
        OVERLAPPED ov{};
        ov.Offset = offset;
        if (LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0U, len, 0U, &ov) == 0) {
            (void)CloseHandle(h);
            return INVALID_HANDLE_VALUE;
        }
        return h;
    };

    // Case A: OS read failure at byte 0 must classify as Io (not InvalidInput).
    {
        TempDir dir("med9_cat_locked_start");
        write_minimal_valid_catalog(dir);
        HANDLE lock = lock_range(dir.path / "ecu_map.json", 0U, 1U);
        REQUIRE(lock != INVALID_HANDLE_VALUE);
        const auto res = DiagCatalog::load(dir.path);
        (void)CloseHandle(lock);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Io);
    }

    // Case B: OS read failure past the first 4096-byte chunk must NOT succeed on truncated valid JSON.
    {
        TempDir dir("med9_cat_locked_mid");
        write_minimal_valid_catalog(dir);
        std::string padded = R"({"1K8907115F": "cdl"})";
        padded.append(5000U, ' ');
        dir.write("ecu_map.json", padded.c_str());

        HANDLE lock = lock_range(dir.path / "ecu_map.json", 4096U, 64U);
        REQUIRE(lock != INVALID_HANDLE_VALUE);
        const auto res = DiagCatalog::load(dir.path);
        (void)CloseHandle(lock);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Io);
    }
}
#endif

TEST_CASE("DiagCatalog strictly rejects missing, malformed, or out-of-range catalog JSON") {
    {
        TempDir dir("med9_cat_missing");
        const auto res = DiagCatalog::load(dir.path);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::Io);
    }
    {
        TempDir dir("med9_cat_bad_json");
        write_minimal_valid_catalog(dir);
        dir.write("ecu_map.json", "{not valid json");
        const auto res = DiagCatalog::load(dir.path);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::InvalidInput);
    }
    {
        TempDir dir("med9_cat_bad_family");
        write_minimal_valid_catalog(dir);
        dir.write("ecu_map.json", R"({"1K8907115F": "unknown_family"})");
        const auto res = DiagCatalog::load(dir.path);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::InvalidInput);
    }
    {
        TempDir dir("med9_cat_bad_group");
        write_minimal_valid_catalog(dir);
        dir.write(
            "measuring_cdl.json",
            R"([{"group":256,"field":1,"name":"Overflow","unit":"","spec":""}])");
        const auto res = DiagCatalog::load(dir.path);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::InvalidInput);
    }
    {
        TempDir dir("med9_cat_bad_field");
        write_minimal_valid_catalog(dir);
        dir.write(
            "measuring_axx.json",
            R"([{"group":1,"field":5,"name":"Bad field","unit":"","spec":""}])");
        const auto res = DiagCatalog::load(dir.path);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::InvalidInput);
    }
    {
        TempDir dir("med9_cat_bad_fault_key");
        write_minimal_valid_catalog(dir);
        dir.write("fault_codes.json", R"({"abc": "Bad"})");
        const auto res = DiagCatalog::load(dir.path);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::InvalidInput);
    }
    {
        TempDir dir("med9_cat_fault_key_range");
        write_minimal_valid_catalog(dir);
        dir.write("fault_codes.json", R"({"103": "Wrong unshifted key"})");
        const auto res = DiagCatalog::load(dir.path);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == med9::ErrorKind::InvalidInput);
    }
}
