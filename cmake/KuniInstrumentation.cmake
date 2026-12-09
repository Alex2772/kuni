include_guard(GLOBAL)

set(KUNI_SANITIZER "none" CACHE STRING "Kuni target instrumentation: none, address-undefined, or thread")
set_property(CACHE KUNI_SANITIZER PROPERTY STRINGS none address-undefined thread)
option(KUNI_COVERAGE "Enable GCC/Clang gcov-compatible coverage on Kuni targets" OFF)

if(NOT KUNI_SANITIZER MATCHES "^(none|address-undefined|thread)$")
    message(FATAL_ERROR "Unsupported KUNI_SANITIZER=${KUNI_SANITIZER}")
endif()
if(KUNI_COVERAGE AND NOT KUNI_SANITIZER STREQUAL "none")
    message(FATAL_ERROR "Coverage and sanitizers require separate build directories")
endif()
if((KUNI_COVERAGE OR NOT KUNI_SANITIZER STREQUAL "none") AND
        (MSVC OR NOT CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$"))
    message(FATAL_ERROR "These instrumentation modes require the GCC/Clang driver on Linux or macOS")
endif()
if(NOT KUNI_SANITIZER STREQUAL "none" AND NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The supported sanitizer presets require a 64-bit target")
endif()

function(kuni_instrument_target target)
    if(KUNI_SANITIZER STREQUAL "address-undefined")
        target_compile_options(${target} PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all
                -fno-omit-frame-pointer -fno-optimize-sibling-calls -UAUI_CATCH_UNHANDLED)
        target_link_options(${target} PRIVATE -fsanitize=address,undefined -fno-sanitize-recover=all)
    elseif(KUNI_SANITIZER STREQUAL "thread")
        target_compile_options(${target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer
                -fno-optimize-sibling-calls -UAUI_CATCH_UNHANDLED)
        target_link_options(${target} PRIVATE -fsanitize=thread)
    endif()
    if(KUNI_COVERAGE)
        target_compile_options(${target} PRIVATE --coverage -O0 -g)
        target_link_options(${target} PRIVATE --coverage)
    endif()
endfunction()

# Deliberately do not set global CMAKE_*_FLAGS or forward these flags through
# AUI.Boot. Cached third-party libraries remain a separate instrumentation domain.
