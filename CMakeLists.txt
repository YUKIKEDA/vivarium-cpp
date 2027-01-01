cmake_minimum_required(VERSION 3.25)

project(vivarium_cpp VERSION 0.1.0 LANGUAGES CXX)

option(VIVARIUM_BUILD_TESTS "Build GoogleTest unit, fuzz, stress, and Python E2E tests" ON)
option(VIVARIUM_BUILD_EXAMPLES "Build console and GUI pump studio examples" ON)
option(VIVARIUM_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(VIVARIUM_ENABLE_SANITIZERS "Enable ASan and UBSan on GCC/Clang" OFF)
option(VIVARIUM_ENABLE_TSAN "Enable ThreadSanitizer on GCC/Clang" OFF)

if(VIVARIUM_ENABLE_SANITIZERS AND VIVARIUM_ENABLE_TSAN)
    message(FATAL_ERROR "Cannot enable VIVARIUM_ENABLE_SANITIZERS and VIVARIUM_ENABLE_TSAN simultaneously.")
endif()

if(VIVARIUM_ENABLE_TSAN AND NOT MSVC)
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)
include(FetchContent)

find_package(Threads REQUIRED)
find_package(Python3 3.11 COMPONENTS Interpreter REQUIRED)

include(CheckCXXSourceCompiles)
include(CheckSymbolExists)
check_cxx_source_compiles(
    "#include <stop_token>\nint main() { std::stop_source s; return s.stop_possible() ? 0 : 1; }"
    VIVARIUM_HAS_NATIVE_STOP_TOKEN
)
if(NOT WIN32)
    set(CMAKE_REQUIRED_DEFINITIONS -D_GNU_SOURCE)
    check_symbol_exists(posix_spawn_file_actions_addchdir "spawn.h" VIVARIUM_HAS_SPAWN_CHDIR_STD)
    check_symbol_exists(posix_spawn_file_actions_addchdir_np "spawn.h" VIVARIUM_HAS_SPAWN_CHDIR_NP)
    unset(CMAKE_REQUIRED_DEFINITIONS)
endif()

# 既存環境の nlohmann_json を優先し、未導入環境のみ FetchContent でプライベート同梱する。
find_package(nlohmann_json 3.11.0 QUIET)
set(VIVARIUM_BUNDLED_JSON FALSE)
if(NOT nlohmann_json_FOUND)
    set(VIVARIUM_BUNDLED_JSON TRUE)
    set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
    set(JSON_Install OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        nlohmann_json
        URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(nlohmann_json)
endif()

# Python ゲストランタイムを C++ 埋め込み文字列ヘッダへ変換する。
set(VIVARIUM_RUNTIME_PY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/python_runtime/vivarium_guest_runtime")
set(VIVARIUM_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(VIVARIUM_EMBEDDED_RUNTIME_HPP "${VIVARIUM_GENERATED_DIR}/embedded_python_runtime.hpp")

add_custom_command(
    OUTPUT "${VIVARIUM_EMBEDDED_RUNTIME_HPP}"
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_python_runtime.py"
            "${VIVARIUM_RUNTIME_PY_DIR}"
            "${VIVARIUM_EMBEDDED_RUNTIME_HPP}"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_python_runtime.py"
        "${VIVARIUM_RUNTIME_PY_DIR}/_errors.py"
        "${VIVARIUM_RUNTIME_PY_DIR}/_shm.py"
        "${VIVARIUM_RUNTIME_PY_DIR}/_runtime.py"
    COMMENT "Embedding vivarium_guest_runtime Python sources"
    VERBATIM
)
add_custom_target(vivarium_embed_runtime DEPENDS "${VIVARIUM_EMBEDDED_RUNTIME_HPP}")

set(VIVARIUM_SOURCES
    src/schema.cpp
    src/python_sdk_emitter.cpp
    src/wire_codec.cpp
    src/execution_gate.cpp
    src/transaction_coordinator.cpp
    src/shared_memory.cpp
    src/session_discovery.cpp
    src/script_supervisor.cpp
    src/sha256.cpp
    src/python_bundler.cpp
    src/host.cpp
)
if(WIN32)
    list(APPEND VIVARIUM_SOURCES src/transport_win32.cpp)
else()
    list(APPEND VIVARIUM_SOURCES src/transport_posix.cpp)
endif()

add_library(vivarium ${VIVARIUM_SOURCES} "${VIVARIUM_EMBEDDED_RUNTIME_HPP}")
add_library(vivarium::vivarium ALIAS vivarium)
add_dependencies(vivarium vivarium_embed_runtime)

target_include_directories(vivarium
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
        $<$<BOOL:${VIVARIUM_BUNDLED_JSON}>:$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/vivarium/bundled>>
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${VIVARIUM_GENERATED_DIR}"
)

target_compile_definitions(vivarium
    PRIVATE
        VIVARIUM_EXPORTS
    PUBLIC
        $<$<BOOL:${BUILD_SHARED_LIBS}>:VIVARIUM_SHARED_BUILD>
)
if(VIVARIUM_HAS_SPAWN_CHDIR_STD)
    target_compile_definitions(vivarium PRIVATE VIVARIUM_HAS_SPAWN_CHDIR_STD)
elseif(VIVARIUM_HAS_SPAWN_CHDIR_NP)
    target_compile_definitions(vivarium PRIVATE VIVARIUM_HAS_SPAWN_CHDIR_NP)
endif()
if(BUILD_SHARED_LIBS AND NOT MSVC)
    set_target_properties(vivarium PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
endif()
if(WIN32)
    set_target_properties(vivarium PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
endif()

if(VIVARIUM_BUNDLED_JSON)
    target_link_libraries(vivarium
        PUBLIC
            $<BUILD_INTERFACE:nlohmann_json::nlohmann_json>
            Threads::Threads
    )
else()
    target_link_libraries(vivarium
        PUBLIC
            nlohmann_json::nlohmann_json
            Threads::Threads
    )
endif()

if(WIN32)
    target_link_libraries(vivarium PUBLIC advapi32 bcrypt winhttp ws2_32)
    target_compile_definitions(vivarium PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
endif()
if(MSVC)
    # 公開ヘッダの UTF-8 コメント・文字列が CP932 等の非 UTF-8 ロケールで誤解釈されるのを防ぐ。
    target_compile_options(vivarium PUBLIC $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
endif()
if(NOT VIVARIUM_HAS_NATIVE_STOP_TOKEN AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # AppleClang 等の libc++ で std::stop_token に必要な実験ライブラリを有効化する。
    target_compile_options(vivarium PUBLIC -fexperimental-library)
    target_link_options(vivarium PUBLIC -fexperimental-library)
endif()

function(vivarium_apply_warnings target_name)
    if(MSVC)
        target_compile_options(${target_name} PRIVATE /W4 /utf-8 /permissive-)
        if(VIVARIUM_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
        if(VIVARIUM_WARNINGS_AS_ERRORS)
            target_compile_options(${target_name} PRIVATE -Werror)
        endif()
        if(VIVARIUM_ENABLE_SANITIZERS)
            target_compile_options(${target_name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
            target_link_options(${target_name} PRIVATE -fsanitize=address,undefined)
        endif()
    endif()
endfunction()

vivarium_apply_warnings(vivarium)

# install(EXPORT) と find_package(Vivarium CONFIG REQUIRED) 対応
install(TARGETS vivarium
    EXPORT VivariumTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
)
install(DIRECTORY include/vivarium DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
if(VIVARIUM_BUNDLED_JSON)
    # 共有プレフィックスの既存 nlohmann_json を上書きしないよう vivarium 配下へ隔離配置する。
    install(DIRECTORY "${nlohmann_json_SOURCE_DIR}/include/nlohmann"
            DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/vivarium/bundled")
endif()
install(EXPORT VivariumTargets
    FILE VivariumTargets.cmake
    NAMESPACE vivarium::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Vivarium"
)
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/VivariumConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/VivariumConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Vivarium"
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/VivariumConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/VivariumConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/VivariumConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/Vivarium"
)

if(VIVARIUM_BUILD_EXAMPLES)
    add_executable(vivarium_console_studio examples/console_studio/main.cpp)
    target_link_libraries(vivarium_console_studio PRIVATE vivarium::vivarium)
    vivarium_apply_warnings(vivarium_console_studio)
    if(WIN32)
        set_target_properties(vivarium_console_studio PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    endif()
    add_custom_command(TARGET vivarium_console_studio POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
                "${CMAKE_CURRENT_SOURCE_DIR}/examples/console_studio/plugins"
                "$<TARGET_FILE_DIR:vivarium_console_studio>/plugins"
    )
    if(WIN32 AND BUILD_SHARED_LIBS)
        add_custom_command(TARGET vivarium_console_studio POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    $<TARGET_RUNTIME_DLLS:vivarium_console_studio>
                    $<TARGET_FILE_DIR:vivarium_console_studio>
            COMMAND_EXPAND_LISTS
        )
    endif()

    add_executable(vivarium_gui_pump_studio examples/gui_pump_studio/main.cpp)
    target_link_libraries(vivarium_gui_pump_studio PRIVATE vivarium::vivarium)
    vivarium_apply_warnings(vivarium_gui_pump_studio)
    if(WIN32)
        set_target_properties(vivarium_gui_pump_studio PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    endif()
    add_custom_command(TARGET vivarium_gui_pump_studio POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
                "${CMAKE_CURRENT_SOURCE_DIR}/examples/gui_pump_studio/plugins"
                "$<TARGET_FILE_DIR:vivarium_gui_pump_studio>/plugins"
    )
    if(WIN32 AND BUILD_SHARED_LIBS)
        add_custom_command(TARGET vivarium_gui_pump_studio POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    $<TARGET_RUNTIME_DLLS:vivarium_gui_pump_studio>
                    $<TARGET_FILE_DIR:vivarium_gui_pump_studio>
            COMMAND_EXPAND_LISTS
        )
    endif()
endif()

if(VIVARIUM_BUILD_TESTS)
    enable_testing()
    find_package(GTest QUIET)
    if(NOT GTest_FOUND)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        FetchContent_Declare(
            googletest
            URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_MakeAvailable(googletest)
    endif()

    add_executable(vivarium_tests
        tests/cpp/test_schema_and_wire.cpp
        tests/cpp/test_sdk_emitter_fuzz.cpp
        tests/cpp/test_shared_memory_stress.cpp
        tests/cpp/test_host_and_ui_queue.cpp
        tests/cpp/test_python_e2e.cpp
    )
    target_include_directories(vivarium_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(vivarium_tests PRIVATE vivarium::vivarium GTest::gtest_main)
    if(WIN32)
        set_target_properties(vivarium_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    endif()
    target_compile_definitions(vivarium_tests PRIVATE
        VIVARIUM_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
        VIVARIUM_PYTHON_EXE="${Python3_EXECUTABLE}"
    )
    vivarium_apply_warnings(vivarium_tests)

    if(WIN32 AND BUILD_SHARED_LIBS)
        add_custom_command(TARGET vivarium_tests POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    $<TARGET_RUNTIME_DLLS:vivarium_tests>
                    $<TARGET_FILE_DIR:vivarium_tests>
            COMMAND_EXPAND_LISTS
        )
    endif()

    include(GoogleTest)
    gtest_discover_tests(vivarium_tests DISCOVERY_TIMEOUT 30)

    add_test(
        NAME vivarium_python_guest_runtime
        COMMAND "${Python3_EXECUTABLE}" -m unittest discover
                -s "${CMAKE_CURRENT_SOURCE_DIR}/tests/python" -v
    )
    set_tests_properties(vivarium_python_guest_runtime PROPERTIES
        ENVIRONMENT "PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/src/python_runtime"
    )
endif()
