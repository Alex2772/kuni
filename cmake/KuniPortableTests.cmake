include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/KuniCTest.cmake")

# Reuse the actual application tests instead of treating a successful configure
# or a trivial standalone C++ program as Windows application coverage.
_aui_import_gtest()
add_executable(KuniPortableTests
        tests/CosineSimilarityUnitTest.cpp
        tests/JsonUtilsUnitTest.cpp
        tests/TimeAgoUnitTest.cpp
        tests/TyposUnitTest.cpp
        tests/MessageEditTrackerTest.cpp
        tests/OpenAIEventDecoderTest.cpp
        tests/EnvironmentTest.cpp
        src/util/Environment.cpp
        src/util/time_ago.cpp
        src/util/typos.cpp)
target_compile_features(KuniPortableTests PRIVATE cxx_std_20)
target_compile_definitions(KuniPortableTests PRIVATE AUI_TESTS_MODULE=1)
target_include_directories(KuniPortableTests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(KuniPortableTests PRIVATE GTest::gmock_main)
aui_link(KuniPortableTests PRIVATE aui::core aui::json)
aui_add_properties(KuniPortableTests)
kuni_instrument_target(KuniPortableTests)
kuni_register_tests(KuniPortableTests kuni.portable)
message(STATUS "Portable unit suite only: the desktop application, TDLib and FileWatcher are not compiled")
