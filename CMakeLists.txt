cmake_minimum_required(VERSION 3.22)

project(kuni
        VERSION 0.0.2 # CI_PROJECT_VERSION
    )

option(BUILD_SHARED_LIBS "Build shared libraries" OFF)
option(BUILD_TESTING "Build and register Kuni tests" ON)
option(KUNI_PORTABLE_TESTS_ONLY "Build the portable core/json tests without the desktop application" OFF)
option(KUNI_ENABLE_LIVE_TESTS "Register the separately gated live service CTest suite" OFF)
option(KUNI_BUILD_ALLOCATION_BENCHMARK "Build the bounded source-level allocation/timing probes" OFF)
option(KUNI_USE_FFMPEG "Enable FFmpeg. Enables video transcription" OFF)

include(cmake/KuniInstrumentation.cmake)
if(BUILD_TESTING)
    enable_testing()
endif()

if(WIN32 AND NOT KUNI_PORTABLE_TESTS_ONLY)
    message(FATAL_ERROR
        "The full Windows application is not supported yet: config.cpp includes UnixIoThread, "
        "and util::FileWatcher has Linux/macOS implementations only. "
        "Use -DKUNI_PORTABLE_TESTS_ONLY=ON to build and run the real portable unit suite. "
        "See docs/testing.md for the remaining full-build gap.")
endif()

# Compiler version check (see README for requirements)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 15)
        message(FATAL_ERROR "Kuni requires GCC 15+. Found: ${CMAKE_CXX_COMPILER_VERSION}. Please upgrade your compiler.")
    endif()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 20)
        message(FATAL_ERROR "Kuni requires Clang 20+. Found: ${CMAKE_CXX_COMPILER_VERSION} (${CMAKE_CXX_COMPILER_ID}). Please upgrade your compiler.")
    endif()
elseif(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS 19.28)
        message(FATAL_ERROR "Kuni requires MSVC 19.28+. Found: ${CMAKE_CXX_COMPILER_VERSION}. Please upgrade your compiler.")
    endif()
else()
    message(WARNING "Unknown compiler: ${CMAKE_CXX_COMPILER_ID}. Build may fail if compiler does not support C++20 coroutines.")
endif()

set(AUI_VERSION v8.0.0-rc.33)

# Use AUI.Boot
include(aui.boot.cmake)

set(AUI_COROUTINES ON CACHE BOOL "Use C++20 coroutines")
auib_mark_var_forwardable(AUI_COROUTINES)

# Portable tests use the same AUI version and application headers, without TDLib,
# the desktop event loop, network clients, or a platform FileWatcher.
if(KUNI_PORTABLE_TESTS_ONLY)
    if(NOT BUILD_TESTING)
        message(FATAL_ERROR "KUNI_PORTABLE_TESTS_ONLY requires BUILD_TESTING=ON")
    endif()
    auib_import(aui https://github.com/aui-framework/aui
            COMPONENTS core json
            VERSION ${AUI_VERSION})
    include(cmake/KuniPortableTests.cmake)
    if(KUNI_BUILD_ALLOCATION_BENCHMARK)
        include(cmake/KuniAllocationBenchmark.cmake)
    endif()
    return()
endif()

# import AUI
auib_import(aui https://github.com/aui-framework/aui
        COMPONENTS core json curl crypt image views
        VERSION ${AUI_VERSION})


auib_import(toml11 https://github.com/ToruNiina/toml11
        VERSION v4.4.0
        CMAKE_ARGS -DTOML11_ENABLE_ACCESS_CHECK=ON
)

auib_import(prometheus-cpp https://github.com/jupp0r/prometheus-cpp
            VERSION v1.3.0
            CMAKE_ARGS -DENABLE_PUSH=OFF -DENABLE_COMPRESSION=OFF -DENABLE_TESTING=OFF
)

set(AUIB_HTTPLIB_VALIDATE OFF)

auib_import(httplib https://github.com/yhirose/cpp-httplib
        VERSION v0.43.1
        CMAKE_ARGS -DHTTPLIB_USE_BROTLI_IF_AVAILABLE=OFF)


auib_import(date https://github.com/HowardHinnant/date)

set(AUIB_TD_VALIDATE OFF)
auib_import(Td https://github.com/tdlib/td
        VERSION 0ae923c493bceb75433de2682ba8ae29cc7bf88d)

aui_executable(${PROJECT_NAME})
target_compile_features(${PROJECT_NAME} PUBLIC cxx_std_20)

# Link required libs
aui_link(${PROJECT_NAME} PUBLIC
        aui::core
        aui::json
        aui::curl
        aui::crypt
        aui::image
        aui::views
        Td::TdStatic
        toml11::toml11
        prometheus-cpp::pull
        httplib::httplib)

if (APPLE)
    target_link_libraries(${PROJECT_NAME} PUBLIC "-framework CoreServices")
endif()

aui_compile_assets(${PROJECT_NAME})
if(BUILD_TESTING)
    # AUI rc.33 creates Tests, but deliberately does not register any CTest tests.
    aui_enable_tests(${PROJECT_NAME})
endif()
kuni_instrument_target(${PROJECT_NAME})
if(TARGET Tests)
    kuni_instrument_target(Tests)
    include(cmake/KuniCTest.cmake)
    kuni_register_tests(Tests kuni.local)
endif()
if(KUNI_BUILD_ALLOCATION_BENCHMARK)
    include(cmake/KuniAllocationBenchmark.cmake)
endif()

# Setup icon, display name, etc
aui_app(TARGET ${PROJECT_NAME}
        NAME "Kuni"
        VENDOR "Alex2772"
        ICON "assets/img/icon.svg"
)

# version info
find_package(Git QUIET)

set(VERSION_TAG "${CMAKE_PROJECT_VERSION}")
set(GIT_REMOTE_URL "unknown")
set(GIT_BRANCH "unknown")
if (GIT_EXECUTABLE)
    execute_process(COMMAND ${GIT_EXECUTABLE} describe --tags --dirty
            OUTPUT_VARIABLE VERSION_TAG
    )
    string(STRIP "${VERSION_TAG}" VERSION_TAG)

    execute_process(COMMAND ${GIT_EXECUTABLE} remote get-url origin
            OUTPUT_VARIABLE GIT_REMOTE_URL
            ERROR_QUIET
    )
    string(STRIP "${GIT_REMOTE_URL}" GIT_REMOTE_URL)

    execute_process(COMMAND ${GIT_EXECUTABLE} rev-parse --abbrev-ref HEAD
            OUTPUT_VARIABLE GIT_BRANCH
            ERROR_QUIET
    )
    string(STRIP "${GIT_BRANCH}" GIT_BRANCH)
endif()

file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/version_info.cpp
"#include <AUI/Common/AStringView.h>\n"
"extern \"C\" AStringView project_version_info() {"
"return R\"("
"Project name: ${CMAKE_PROJECT_NAME}\n"
"Version: ${VERSION_TAG}\n"
"Git remote: ${GIT_REMOTE_URL}\n"
"Branch: ${GIT_BRANCH}\n"
")\";"
"}"
)
target_sources(${PROJECT_NAME} PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/version_info.cpp)

# optional features
foreach (_feature_switch KUNI_USE_FFMPEG)
    if (${${_feature_switch}})
        target_compile_definitions(${PROJECT_NAME} PUBLIC ${_feature_switch}=1)
        if(TARGET Tests)
            target_compile_definitions(Tests PUBLIC ${_feature_switch}=1)
        endif()
        message(STATUS "[Feature switch] ${_feature_switch}=1")
    else()
        target_compile_definitions(${PROJECT_NAME} PUBLIC ${_feature_switch}=0)
        if(TARGET Tests)
            target_compile_definitions(Tests PUBLIC ${_feature_switch}=0)
        endif()
        message(STATUS "[Feature switch] ${_feature_switch}=0")
    endif()
endforeach ()

if (KUNI_USE_FFMPEG)
    # FFmpeg for video frame extraction (libavcodec/libavformat/libswscale)
    # and PCM->OGG/Opus voice transcoding (libswresample).
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED libavcodec libavformat libavutil libswscale libswresample)
    target_include_directories(${PROJECT_NAME} PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(${PROJECT_NAME} PUBLIC ${FFMPEG_LINK_LIBRARIES})
    if(TARGET Tests)
        target_include_directories(Tests PRIVATE ${FFMPEG_INCLUDE_DIRS})
        target_link_libraries(Tests PUBLIC ${FFMPEG_LINK_LIBRARIES})
    endif()
endif ()
