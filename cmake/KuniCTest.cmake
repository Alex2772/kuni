include_guard(GLOBAL)
find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)

function(kuni_register_tests target local_name)
    set(_workdir "${CMAKE_BINARY_DIR}/test-work/${local_name}")
    file(MAKE_DIRECTORY "${_workdir}")
    add_test(NAME ${local_name}
            COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../tools/validation/run_gtests.py"
                --mode local --executable "$<TARGET_FILE:${target}>" --xml "${_workdir}/gtest.xml"
                --filter=-*Integration* --timeout 170)
    set_tests_properties(${local_name} PROPERTIES
            WORKING_DIRECTORY "${_workdir}"
            LABELS "local"
            TIMEOUT 180
            RUN_SERIAL TRUE)

    if(KUNI_ENABLE_LIVE_TESTS AND target STREQUAL "Tests")
        set(_live_workdir "${CMAKE_BINARY_DIR}/test-work/kuni.live")
        file(MAKE_DIRECTORY "${_live_workdir}")
        add_test(NAME kuni.live
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../tools/validation/run_gtests.py"
                    --mode live --executable "$<TARGET_FILE:${target}>" --xml "${_live_workdir}/gtest.xml"
                    --filter=*Integration* --timeout 890)
        set_tests_properties(kuni.live PROPERTIES
                WORKING_DIRECTORY "${_live_workdir}"
                LABELS "live"
                TIMEOUT 900
                SKIP_RETURN_CODE 77
                RUN_SERIAL TRUE)
        # Service-specific KUNI_TEST_* flags must still be explicitly supplied.
        # Their GTEST_SKIP gates live inside the tests, including direct runs.
        add_test(NAME kuni.telegram-availability
                COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../tools/validation/telegram_probe.py"
                    --output "${_live_workdir}/telegram-availability.json")
        set_tests_properties(kuni.telegram-availability PROPERTIES
                WORKING_DIRECTORY "${_live_workdir}"
                LABELS "live;network;availability"
                TIMEOUT 45
                SKIP_RETURN_CODE 77
                RUN_SERIAL TRUE)
    endif()
endfunction()

add_test(NAME kuni.validation-tools
        COMMAND "${Python3_EXECUTABLE}" -B -m unittest discover
            -s "${CMAKE_CURRENT_LIST_DIR}/../tools/validation" -p "test_*.py")
set_tests_properties(kuni.validation-tools PROPERTIES LABELS "local;infrastructure" TIMEOUT 45)
