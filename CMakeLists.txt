cmake_minimum_required(VERSION 3.25)

# Force static (/MT) for release and dynamic (/MD) for ASan via CMP0091.
cmake_policy(SET CMP0091 NEW)

project(med91-flasher LANGUAGES CXX)

if(NOT MSVC)
    message(FATAL_ERROR "med91-flasher requires MSVC 2022 x86.")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
    message(FATAL_ERROR
        "med91-flasher must be built as 32-bit x86 (op20pt32.dll is x86-only). "
        "Detected CMAKE_SIZEOF_VOID_P=${CMAKE_SIZEOF_VOID_P}.")
endif()

option(MED9_BUILD_UI "Build the static Qt 5.15.19 med91-flasher executable" OFF)
option(MED9_ENABLE_ASAN "Build with MSVC AddressSanitizer (/MD + /fsanitize=address)" OFF)
option(MED9_BUILD_TESTS "Build test targets" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MED9_ENABLE_ASAN)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
else()
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# Shared strict compiler options for all med91-flasher targets.
add_library(med9_strict_options INTERFACE)
target_compile_options(med9_strict_options INTERFACE
    /std:c++20
    /W4
    /WX
    /we4834
    /we4062
    /utf-8
    /permissive-
    /Zc:__cplusplus
    /external:anglebrackets
    /external:W0
)

if(MED9_ENABLE_ASAN)
    target_compile_options(med9_strict_options INTERFACE /fsanitize=address /Zi)
    target_link_options(med9_strict_options INTERFACE /INCREMENTAL:NO)
else()
    # Strip local source paths and PDB references from release binaries.
    target_compile_options(med9_strict_options INTERFACE "/d1trimfile:${CMAKE_SOURCE_DIR}/")
    target_link_options(med9_strict_options INTERFACE /DEBUG:NONE /INCREMENTAL:NO)
endif()

find_program(MED9_PY_LAUNCHER NAMES py REQUIRED)

# Required diagnostic catalog JSON files.
set(MED9_DATA_FILES
    "${CMAKE_SOURCE_DIR}/data/ecu_map.json"
    "${CMAKE_SOURCE_DIR}/data/measuring_axx.json"
    "${CMAKE_SOURCE_DIR}/data/measuring_cdl.json"
    "${CMAKE_SOURCE_DIR}/data/fault_codes.json"
)
foreach(_data_file IN LISTS MED9_DATA_FILES)
    if(NOT EXISTS "${_data_file}")
        message(FATAL_ERROR "Missing required diagnostic catalog file: ${_data_file}")
    endif()
endforeach()

# --- 1. med9read (read-only: core, link, diag; nlohmann private to diag) ---
add_library(med9read STATIC
    src/core/result.cpp
    src/core/protocol.cpp
    src/link/capture.cpp
    src/link/clock.cpp
    src/link/j2534_discovery.cpp
    src/link/openport_tp20.cpp
    src/link/private/j2534.cpp
    src/diag/catalog.cpp
    src/diag/csv.cpp
    src/diag/diag.cpp
    src/diag/measuring.cpp
)
target_include_directories(med9read
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src/core"
        "${CMAKE_SOURCE_DIR}/src/link"
        "${CMAKE_SOURCE_DIR}/src/diag"
    PRIVATE
        "${CMAKE_SOURCE_DIR}/third_party/nlohmann"
)
target_compile_options(med9read PRIVATE "/external:I${CMAKE_SOURCE_DIR}/third_party/nlohmann")
target_link_libraries(med9read PRIVATE med9_strict_options advapi32)

# --- 2. med9faults (DTC read/freeze-frame + private 14 FF 00 clear helper) ---
add_library(med9faults STATIC
    src/faults/faults.cpp
)
target_include_directories(med9faults
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src/faults"
)
target_link_libraries(med9faults
    PUBLIC
        med9read
    PRIVATE
        med9_strict_options
)

# --- 3. med9flash (MED9.1 cal-only flasher + private programming wire helpers) ---
add_library(med9flash STATIC
    src/flash/checksum.cpp
    src/flash/flasher.cpp
    src/flash/private/wire.cpp
    src/flash/private/coderobert.cpp
)
target_include_directories(med9flash
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src/flash"
)
target_link_libraries(med9flash
    PUBLIC
        med9read
    PRIVATE
        med9_strict_options
)

# --- 4. med9engine (C++17-clean facade; INTERFACE include dir is src/engine ONLY) ---
add_library(med9engine STATIC
    src/engine/engine.cpp
)
target_include_directories(med9engine
    PUBLIC
        "${CMAKE_SOURCE_DIR}/src/engine"
)
target_link_libraries(med9engine
    PRIVATE
        med9_strict_options
        med9flash
        med9faults
)

# --- 5. med9ui (static Qt 5.15.19 x86; only target linking Qt; includes engine.hpp ONLY) ---
if(MED9_BUILD_UI)
    find_package(Qt5 5.15 REQUIRED COMPONENTS Widgets)

    set(CMAKE_AUTOMOC ON)

    add_executable(med9ui WIN32
        src/ui/main.cpp
        src/ui/main_window.cpp
        src/ui/measuring_dialog.cpp
        src/ui/fault_codes_dialog.cpp
        src/ui/ui_format.cpp
    )
    set_target_properties(med9ui PROPERTIES OUTPUT_NAME "med91-flasher")
    target_link_libraries(med9ui PRIVATE
        med9_strict_options
        med9engine
        Qt5::Widgets
        Qt5::WinMain
    )

    if(TARGET Qt5::QWindowsIntegrationPlugin)
        target_link_libraries(med9ui PRIVATE Qt5::QWindowsIntegrationPlugin)
    endif()
    if(TARGET Qt5::QWindowsVistaStylePlugin)
        target_link_libraries(med9ui PRIVATE Qt5::QWindowsVistaStylePlugin)
    endif()

    # Mark Qt headers as external so Qt 5.15 headers emit zero warnings under /W4 /WX.
    foreach(_qt_tgt IN ITEMS Qt5::Core Qt5::Gui Qt5::Widgets)
        if(TARGET ${_qt_tgt})
            get_target_property(_qt_inc ${_qt_tgt} INTERFACE_INCLUDE_DIRECTORIES)
            if(_qt_inc)
                foreach(_dir IN LISTS _qt_inc)
                    target_compile_options(med9ui PRIVATE "/external:I${_dir}")
                endforeach()
            endif()
        endif()
    endforeach()

    # Stage data/*.json beside med91-flasher.exe and relocate static Qt's qt_prfxpath slot.
    add_custom_command(TARGET med9ui POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:med9ui>/data"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            ${MED9_DATA_FILES}
            "$<TARGET_FILE_DIR:med9ui>/data"
        COMMAND "${MED9_PY_LAUNCHER}" -3.13 "${CMAKE_SOURCE_DIR}/tools/check_binary.py"
            --scrub-qt-prefix "$<TARGET_FILE:med9ui>"
        COMMENT "Staging data/*.json and relocating static Qt prefix path"
    )
endif()

# --- Tests (Qt-free) ---
if(MED9_BUILD_TESTS)
    enable_testing()

    add_executable(asan_probe tests/asan_probe.cpp)
    target_link_libraries(asan_probe PRIVATE med9_strict_options)

    add_test(NAME asan_probe_ok COMMAND asan_probe)

    if(MED9_ENABLE_ASAN)
        add_test(NAME asan_probe_catches_oob COMMAND asan_probe --trigger-oob)
        set_tests_properties(asan_probe_catches_oob PROPERTIES
            PASS_REGULAR_EXPRESSION "AddressSanitizer: heap-buffer-overflow"
        )
    endif()

    add_test(NAME pe_i386_asan_probe
        COMMAND "${MED9_PY_LAUNCHER}" -3.13 "${CMAKE_SOURCE_DIR}/tools/check_binary.py"
            --pe-only "$<TARGET_FILE:asan_probe>"
    )

    add_library(mock_j2534 SHARED
        tests/mock_j2534_dll.cpp
        tests/mock_j2534.def
    )
    target_include_directories(mock_j2534 PRIVATE
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/src/core"
        "${CMAKE_SOURCE_DIR}/src/link"
    )
    target_link_libraries(mock_j2534 PRIVATE med9_strict_options)

    add_executable(med9_tests
        tests/test_main.cpp
        tests/result_tests.cpp
        tests/transport_tests.cpp
        tests/engine_basics_tests.cpp
        tests/protocol_tests.cpp
        tests/coderobert_tests.cpp
        tests/checksum_tests.cpp
        tests/prepare_cal_tests.cpp
        tests/capture_tests.cpp
        tests/j2534_discovery_tests.cpp
        tests/j2534_tests.cpp
        tests/openport_tp20_tests.cpp
        tests/sim/firmware_ecu.cpp
        tests/sim_tests.cpp
        tests/flash_session_tests.cpp
        tests/flash_frame_bytes_tests.cpp
        tests/flash_cal_tests.cpp
        tests/measuring_tests.cpp
        tests/catalog_tests.cpp
        tests/diag_session_tests.cpp
        tests/csv_tests.cpp
        tests/faults_tests.cpp
        tests/engine_e2e_tests.cpp
        src/ui/ui_format.cpp
        tests/ui_format_tests.cpp
    )
    target_compile_options(med9_tests PRIVATE "/external:I${CMAKE_SOURCE_DIR}/third_party")
    target_include_directories(med9_tests PRIVATE
        "${CMAKE_SOURCE_DIR}/third_party"
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/tests"
    )
    target_compile_definitions(med9_tests PRIVATE
        "MED9_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\""
        "MED9_MOCK_J2534_DLL=\"$<TARGET_FILE:mock_j2534>\""
    )
    add_dependencies(med9_tests mock_j2534)
    target_link_libraries(med9_tests PRIVATE med9_strict_options med9engine med9flash med9faults med9read)
    add_test(NAME med9_tests COMMAND med9_tests)

    add_executable(value_on_error_aborts tests/value_on_error_aborts.cpp)
    target_link_libraries(value_on_error_aborts PRIVATE med9_strict_options med9read)
    add_test(NAME value_on_error_aborts COMMAND value_on_error_aborts)
    set_tests_properties(value_on_error_aborts PROPERTIES
        PASS_REGULAR_EXPRESSION "med9::Result::value\\(\\) called on error \\(Protocol\\): deliberate abort check"
        FAIL_REGULAR_EXPRESSION "DID_NOT_ABORT"
    )

    add_executable(dropped_result_does_not_compile EXCLUDE_FROM_ALL
        tests/compile_fail/dropped_result.cpp
    )
    target_link_libraries(dropped_result_does_not_compile PRIVATE med9_strict_options med9read)
    add_test(NAME dropped_result_does_not_compile
        COMMAND "${CMAKE_COMMAND}" --build "${CMAKE_BINARY_DIR}" --target dropped_result_does_not_compile
    )
    set_tests_properties(dropped_result_does_not_compile PROPERTIES
        PASS_REGULAR_EXPRESSION "C4834"
    )

    # Verify src/engine/engine.hpp is strictly C++17-clean and self-contained.
    add_executable(engine_hpp_cxx17 tests/engine_hpp_cxx17.cpp)
    set_target_properties(engine_hpp_cxx17 PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    target_compile_options(engine_hpp_cxx17 PRIVATE
        /std:c++17
        /W4
        /WX
        /we4834
        /we4062
        /utf-8
        /permissive-
        /Zc:__cplusplus
        /external:anglebrackets
        /external:W0
    )
    if(MED9_ENABLE_ASAN)
        target_compile_options(engine_hpp_cxx17 PRIVATE /fsanitize=address /Zi)
        target_link_options(engine_hpp_cxx17 PRIVATE /INCREMENTAL:NO)
    endif()
    target_link_libraries(engine_hpp_cxx17 PRIVATE med9engine)
    add_test(NAME engine_hpp_cxx17 COMMAND engine_hpp_cxx17)

    # Verify private/ boundaries, module dependency rules, Qt/Windows isolation, and reinterpret_cast allowlist.
    add_executable(private_headers tests/private_headers.cpp)
    target_compile_definitions(private_headers PRIVATE "MED9_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\"")
    target_link_libraries(private_headers PRIVATE med9_strict_options)
    add_test(NAME private_headers COMMAND private_headers)
endif()
