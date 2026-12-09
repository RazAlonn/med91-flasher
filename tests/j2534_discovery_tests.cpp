#include "j2534_discovery.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

TEST_CASE("sort_j2534_drivers places OpenPort 2.0 first and deduplicates case-insensitively") {
    std::vector<med9::J2534Driver> input = {
        {"Zeta Interface", R"(C:\Drivers\zeta32.dll)"},
        {"Alpha PassThru", R"(C:\Drivers\alpha.dll)"},
        {"Tactrix Inc. - OpenPort 2.0 J2534 ISO/CAN/VPW/PWM", R"(C:\Windows\SysWOW64\op20pt32.dll)"},
        {"Duplicate OpenPort", R"(c:\windows\syswow64\OP20PT32.DLL)"},
        {"Tactrix Other", R"(C:\Drivers\tactrix_alt.dll)"},
        {"Empty Path Entry", ""},
    };

    const auto sorted = med9::sort_j2534_drivers(std::move(input));
    REQUIRE(sorted.size() == 4U);
    CHECK(sorted.at(0).dll_path == R"(C:\Windows\SysWOW64\op20pt32.dll)");
    CHECK(sorted.at(1).name == "Tactrix Other");
    CHECK(sorted.at(2).name == "Alpha PassThru");
    CHECK(sorted.at(3).name == "Zeta Interface");
}

TEST_CASE("driver_dll_exists distinguishes missing paths, directories, and regular files") {
    CHECK(!med9::driver_dll_exists(""));
    CHECK(!med9::driver_dll_exists(R"(C:\does\not\exist\op20pt32.dll)"));

    const auto tmp_dir = std::filesystem::temp_directory_path();
    CHECK(!med9::driver_dll_exists(tmp_dir.string()));

    const auto probe_file = tmp_dir / "med9_test_dummy_j2534.dll";
    {
        std::ofstream out(probe_file, std::ios::binary);
        out << "stub";
    }
    CHECK(med9::driver_dll_exists(probe_file.string()));
    std::error_code ec;
    std::filesystem::remove(probe_file, ec);
    CHECK(!med9::driver_dll_exists(probe_file.string()));
}

TEST_CASE("discover_j2534_drivers safely enumerates registry and returns only existing DLLs") {
    const auto drivers = med9::discover_j2534_drivers();
    for (const auto& drv : drivers) {
        CHECK(!drv.name.empty());
        CHECK(!drv.dll_path.empty());
        CHECK(med9::driver_dll_exists(drv.dll_path));
    }
}
