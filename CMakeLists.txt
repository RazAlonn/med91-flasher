cmake_minimum_required(VERSION 3.25)

# Force static (/MT) for release and dynamic (/MD) for ASan via CMP0091.
cmake_policy(SET CMP0091 NEW)

if(APPLE AND NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
    set(CMAKE_OSX_DEPLOYMENT_TARGET "13.3" CACHE STRING "Minimum macOS deployment version")
endif()

project(med91-flasher LANGUAGES CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR
        "med91-flasher requires a 64-bit toolchain. "
        "Detected CMAKE_SIZEOF_VOID_P=${CMAKE_SIZEOF_VOID_P}.")
endif()

option(MED9_BUILD_UI "Build the Qt 6 med91-flasher executable" OFF)
option(MED9_ENABLE_ASAN "Build with AddressSanitizer" OFF)
option(MED9_BUILD_TESTS "Build test targets" ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    if(MED9_ENABLE_ASAN)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL")
    else()
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
endif()

# Shared strict compiler options for all med91-flasher targets.
add_library(med9_strict_options INTERFACE)
if(MSVC)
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
else()
    target_compile_options(med9_strict_options INTERFACE
        -Wall
        -Wextra
        -Werror
        -Wswitch-enum
        -Werror=unused-result
    )
    if(MED9_ENABLE_ASAN)
        target_compile_options(med9_strict_options INTERFACE
            -fsanitize=address,undefined
            -fno-omit-frame-pointer
            -g
        )
        target_link_options(med9_strict_options INTERFACE -fsanitize=address,undefined)
    endif()
endif()

if(WIN32)
    find_program(MED9_PY_LAUNCHER NAMES py python3 python)
endif()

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

# Shared OpenPort 2.0 native driver library (Git submodule).
set(OPENPORT2_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(OPENPORT2_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(OPENPORT2_ENABLE_ASAN ${MED9_ENABLE_ASAN} CACHE BOOL "" FORCE)
add_subdirectory(third_party/openport2)

# --- 1. med9read (read-only: core, link, diag; nlohmann private to diag; openport2 private to link) ---
add_library(med9read STATIC
    src/core/result.cpp
    src/core/protocol.cpp
    src/link/capture.cpp
    src/link/clock.cpp
    src/link/link.cpp
    src/link/tp20_setup.cpp
    src/link/tp20_data.cpp
    src/link/private/openport_can_port.cpp
    src/link/private/os_env.cpp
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
if(MSVC)
    target_compile_options(med9read PRIVATE "/external:I${CMAKE_SOURCE_DIR}/third_party/nlohmann")
else()
    target_include_directories(med9read SYSTEM PRIVATE "${CMAKE_SOURCE_DIR}/third_party/nlohmann")
endif()
target_link_libraries(med9read PRIVATE med9_strict_options openport2::openport2)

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
    src/engine/engine_flash.cpp
    src/engine/engine_diag.cpp
    src/engine/private/engine_mapping.cpp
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
if(UNIX AND NOT APPLE)
    find_package(Threads REQUIRED)
    target_link_libraries(med9engine PRIVATE Threads::Threads)
endif()

# --- 5. med9ui (Qt 6; only target linking Qt; includes engine.hpp ONLY) ---
if(MED9_BUILD_UI)
    find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets)

    set(CMAKE_AUTOMOC ON)

    if(WIN32)
        qt_add_executable(med9ui WIN32
            src/ui/main.cpp
            src/ui/main_window.cpp
            src/ui/measuring_dialog.cpp
            src/ui/fault_codes_dialog.cpp
            src/ui/ui_format.cpp
        )
    elseif(APPLE)
        qt_add_executable(med9ui MACOSX_BUNDLE
            src/ui/main.cpp
            src/ui/main_window.cpp
            src/ui/measuring_dialog.cpp
            src/ui/fault_codes_dialog.cpp
            src/ui/ui_format.cpp
        )
    else()
        qt_add_executable(med9ui
            src/ui/main.cpp
            src/ui/main_window.cpp
            src/ui/measuring_dialog.cpp
            src/ui/fault_codes_dialog.cpp
            src/ui/ui_format.cpp
        )
    endif()

    set_target_properties(med9ui PROPERTIES OUTPUT_NAME "med91-flasher")
    target_link_libraries(med9ui PRIVATE
        med9_strict_options
        med9engine
        Qt6::Widgets
    )

    if(MSVC)
        foreach(_qt_tgt IN ITEMS Qt6::Core Qt6::Gui Qt6::Widgets)
            if(TARGET ${_qt_tgt})
                get_target_property(_qt_inc ${_qt_tgt} INTERFACE_INCLUDE_DIRECTORIES)
                if(_qt_inc)
                    foreach(_dir IN LISTS _qt_inc)
                        target_compile_options(med9ui PRIVATE "/external:I${_dir}")
                    endforeach()
                endif()
            endif()
        endforeach()
    endif()

    if(APPLE)
        add_custom_command(TARGET med9ui POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_BUNDLE_CONTENT_DIR:med9ui>/Resources/data"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${MED9_DATA_FILES}
                "$<TARGET_BUNDLE_CONTENT_DIR:med9ui>/Resources/data"
            COMMENT "Staging data/*.json inside macOS app bundle Resources"
        )
    else()
        add_custom_command(TARGET med9ui POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:med9ui>/data"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${MED9_DATA_FILES}
                "$<TARGET_FILE_DIR:med9ui>/data"
            COMMENT "Staging data/*.json beside med91-flasher"
        )
        if(WIN32 AND MED9_PY_LAUNCHER)
            add_custom_command(TARGET med9ui POST_BUILD
                COMMAND "${MED9_PY_LAUNCHER}" "${CMAKE_SOURCE_DIR}/tools/check_binary.py"
                    --scrub-qt-prefix "$<TARGET_FILE:med9ui>"
                COMMENT "Relocating static Qt prefix path"
            )
        endif()
    endif()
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
            ENVIRONMENT "ASAN_OPTIONS=abort_on_error=0:detect_leaks=0"
        )
    endif()

    if(WIN32 AND MED9_PY_LAUNCHER)
        add_test(NAME pe_x64_asan_probe
            COMMAND "${MED9_PY_LAUNCHER}" "${CMAKE_SOURCE_DIR}/tools/check_binary.py"
                --pe-only "$<TARGET_FILE:asan_probe>"
        )
    endif()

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
    if(MSVC)
        target_compile_options(med9_tests PRIVATE
            "/external:I${CMAKE_SOURCE_DIR}/third_party"
            "/external:I${CMAKE_SOURCE_DIR}/third_party/openport2/include"
            "/external:I${CMAKE_SOURCE_DIR}/third_party/openport2/src"
            "/external:I${CMAKE_SOURCE_DIR}/third_party/openport2/tests"
        )
    else()
        target_include_directories(med9_tests SYSTEM PRIVATE
            "${CMAKE_SOURCE_DIR}/third_party"
            "${CMAKE_SOURCE_DIR}/third_party/openport2/include"
            "${CMAKE_SOURCE_DIR}/third_party/openport2/src"
            "${CMAKE_SOURCE_DIR}/third_party/openport2/tests"
        )
    endif()
    target_include_directories(med9_tests PRIVATE
        "${CMAKE_SOURCE_DIR}/third_party"
        "${CMAKE_SOURCE_DIR}/third_party/openport2/include"
        "${CMAKE_SOURCE_DIR}/third_party/openport2/src"
        "${CMAKE_SOURCE_DIR}/third_party/openport2/tests"
        "${CMAKE_SOURCE_DIR}/src"
        "${CMAKE_SOURCE_DIR}/tests"
    )
    target_compile_definitions(med9_tests PRIVATE
        "MED9_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\""
    )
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
        PASS_REGULAR_EXPRESSION "C4834|unused-result|ignoring return value"
    )

    # Verify src/engine/engine.hpp is strictly C++17-clean and self-contained.
    add_executable(engine_hpp_cxx17 tests/engine_hpp_cxx17.cpp)
    set_target_properties(engine_hpp_cxx17 PROPERTIES
        CXX_STANDARD 17
        CXX_STANDARD_REQUIRED ON
        CXX_EXTENSIONS OFF
    )
    if(MSVC)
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
    else()
        target_compile_options(engine_hpp_cxx17 PRIVATE
            -Wall
            -Wextra
            -Werror
            -Wswitch-enum
            -Werror=unused-result
        )
        if(MED9_ENABLE_ASAN)
            target_compile_options(engine_hpp_cxx17 PRIVATE
                -fsanitize=address,undefined
                -fno-omit-frame-pointer
                -g
            )
            target_link_options(engine_hpp_cxx17 PRIVATE -fsanitize=address,undefined)
        endif()
    endif()
    target_link_libraries(engine_hpp_cxx17 PRIVATE med9engine)
    add_test(NAME engine_hpp_cxx17 COMMAND engine_hpp_cxx17)

    # Verify private/ boundaries, module dependency rules, Qt/OS isolation, and zero reinterpret_cast in src/.
    add_executable(private_headers tests/private_headers.cpp)
    target_compile_definitions(private_headers PRIVATE "MED9_SOURCE_DIR=\"${CMAKE_SOURCE_DIR}\"")
    target_link_libraries(private_headers PRIVATE med9_strict_options)
    add_test(NAME private_headers COMMAND private_headers)
endif()
