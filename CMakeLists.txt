cmake_minimum_required(VERSION 3.18)

project(kuni
        VERSION 0.0.2 # CI_PROJECT_VERSION
    )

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




option(BUILD_SHARED_LIBS OFF)
option(KUNI_USE_FFMPEG "Enable FFmpeg. Enables video transcription" OFF)


set(AUI_VERSION 68ccbe0833fef786a2ae32bd1a50c83e2e5487a1)

# Use AUI.Boot
include(aui.boot.cmake)

set(AUI_COROUTINES "Use C++20 coroutines" ON)
auib_mark_var_forwardable(AUI_COROUTINES)

# aui.audio links CoreAudio etc. by absolute SDK paths on macOS, which fails AUI.Boot's portability check
set(AUIB_AUI_VALIDATE OFF)

# import AUI
auib_import(aui https://github.com/aui-framework/aui
        COMPONENTS core json curl crypt image views audio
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
        CMAKE_ARGS -DHTTPLIB_USE_BROTLI_IF_AVAILABLE=OFF -DHTTPLIB_REQUIRE_OPENSSL=ON)


auib_import(date https://github.com/HowardHinnant/date)

set(AUIB_TD_VALIDATE OFF)
auib_import(Td https://github.com/tdlib/td
        VERSION 0ae923c493bceb75433de2682ba8ae29cc7bf88d)

aui_executable(${PROJECT_NAME})

# Link required libs
aui_link(${PROJECT_NAME} PUBLIC
        aui::core
        aui::json
        aui::curl
        aui::crypt
        aui::image
        aui::views
        aui::audio
        Td::TdStatic
        toml11::toml11
        prometheus-cpp::pull
        httplib::httplib)

if (APPLE)
    target_link_libraries(${PROJECT_NAME} PUBLIC "-framework CoreServices")
endif()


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

aui_compile_assets(${PROJECT_NAME})
aui_enable_tests(${PROJECT_NAME})

# Alex2772 (11 Dec 2026): the Tests binary guards its own address space (RLIMIT_AS): a runaway test must die
# with bad_alloc in seconds, not eat the machine (on 11 Dec 2026 one OOM'd the host at 35 GB resident inside
# the agent's cgroup). Measured peak of a normal full run: 5.6 GB virtual, 0.7 GB resident; the cap is
# several times the peak. AUI generates test_main_Tests.cpp at configure time, so the guarded main is
# written over it here, after aui_enable_tests; keep the generated body when AUI's changes.
if (NOT CMAKE_CROSSCOMPILING AND TARGET Tests)
    file(WRITE ${CMAKE_BINARY_DIR}/test_main_Tests.cpp [[
#include <gmock/gmock.h>

#ifdef __linux
#include <sys/resource.h>

// several times the measured peak of a normal full run (5.6 GB of address space): a legit suite fits, a
// runaway allocation dies with bad_alloc the moment it crosses the line
static constexpr rlim_t TESTS_ADDRESS_SPACE_CAP = 16ull * 1024 * 1024 * 1024;

static void limitAddressSpace() {
    rlimit limit {};
    if (getrlimit(RLIMIT_AS, &limit) != 0) {
        return;
    }
    limit.rlim_cur = TESTS_ADDRESS_SPACE_CAP;
    if (limit.rlim_max != RLIM_INFINITY && limit.rlim_max < limit.rlim_cur) {
        limit.rlim_cur = limit.rlim_max;   // a hard limit below the cap wins
    }
    setrlimit(RLIMIT_AS, &limit);
}
#endif

int main(int argc, char **argv) {
#ifdef __linux
#ifdef AUI_CATCH_UNHANDLED
    extern void aui_init_signal_handler();
    aui_init_signal_handler();
#endif
    limitAddressSpace();
#endif
    // Since Google Mock depends on Google Test, InitGoogleMock() is
    // also responsible for initializing Google Test.  Therefore there's
    testing::InitGoogleMock(&argc, argv);
    return RUN_ALL_TESTS();
    }]])
endif()

# Setup icon, display name, etc
aui_app(TARGET ${PROJECT_NAME}
        NAME "Kuni"
        VENDOR "Alex2772"
        ICON "assets/img/icon.svg"
)

target_include_directories(Tests PRIVATE tests/)

# optional features
foreach (_feature_switch KUNI_USE_FFMPEG)
    if (${${_feature_switch}})
        target_compile_definitions(${PROJECT_NAME} PUBLIC ${_feature_switch}=1)
        target_compile_definitions(Tests PUBLIC ${_feature_switch}=1)
        message(STATUS "[Feature switch] ${_feature_switch}=1")
    else()
        target_compile_definitions(${PROJECT_NAME} PUBLIC ${_feature_switch}=0)
        target_compile_definitions(Tests PUBLIC ${_feature_switch}=0)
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
    target_include_directories(Tests PRIVATE ${FFMPEG_INCLUDE_DIRS})
    target_link_libraries(Tests PUBLIC ${FFMPEG_LINK_LIBRARIES})
endif ()

if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../kuni-private/CMakeLists.txt")
    # for developing private/instance-specific stuff
    add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../kuni-private" "kuni-private")
endif ()

